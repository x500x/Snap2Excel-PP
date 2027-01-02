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
#include <imm.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <malloc.h>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "atomic_export.h"
#include "batch_state.h"
#include "crash_dump.h"
#include "dl_models.h"
#include "logger.h"
#include "image_decode.h"
#include "mineru_vlm.h"
#include "model_fetch.h"
#include "offline_bundle.h"
#include "proofread_engine.h"
#include "workspace_io.h"
#include "workspace_state.h"
#include "pdf_merge.h"
#include "pdf_render.h"
#include "recognizer.h"
#include "runtime_check.h"
#include "table_editor.h"
#include "win_path.h"
#include "export_formats.h"
#include "doc_converter.h"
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
#pragma comment(lib, "imm32.lib")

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
constexpr UINT WM_APP_CLEANUP_DONE = WM_APP + 12;
constexpr UINT WM_APP_OFFLINE_PROGRESS = WM_APP + 13;
constexpr UINT WM_APP_OFFLINE_DONE = WM_APP + 14;
constexpr UINT WM_APP_DOCX_DONE = WM_APP + 15;
constexpr UINT WM_APP_DOCX_PROGRESS = WM_APP + 16;
constexpr UINT WM_APP_LAYOUT_DONE = WM_APP + 17;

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
constexpr int kTrayMenuBgPopup = 9007;
constexpr int kTrayMenuBgWps = 9008;
constexpr int kBgActionPopup = 0;
constexpr int kBgActionCopyTsv = 1;
constexpr int kBgActionSendToWps = 2;
constexpr int kCellMenuEdit = 9101;
constexpr int kCellMenuCopyCell = 9102;
constexpr int kCellMenuCopyRow = 9103;
constexpr int kCellMenuCopyCol = 9104;
constexpr int kCellMenuCopyTable = 9105;
constexpr int kCellMenuExportXlsx = 9106;
constexpr int kCellMenuCut = 9107;
constexpr int kCellMenuPaste = 9108;
constexpr int kCellMenuClear = 9109;
constexpr int kCellMenuMerge = 9110;
constexpr int kCellMenuUnmerge = 9111;
constexpr int kCellMenuInsertRowAbove = 9112;
constexpr int kCellMenuInsertRowBelow = 9113;
constexpr int kCellMenuDeleteRows = 9114;
constexpr int kCellMenuInsertColLeft = 9115;
constexpr int kCellMenuInsertColRight = 9116;
constexpr int kCellMenuDeleteCols = 9117;
constexpr int kCellMenuUndo = 9118;
constexpr int kCellMenuRedo = 9119;
constexpr int kCellMenuResetTable = 9120;
constexpr int kCellMenuAlignCenter = 9121;
constexpr int kCellMenuAlignLeft = 9122;
constexpr int kCellMenuAlignRight = 9123;
constexpr int kCellMenuVerifyCell = 9124;
constexpr int kCellMenuForceText = 9125;
constexpr int kCellMenuFlagReview = 9126;
constexpr int kCellMenuRevertCell = 9127;
constexpr int kCellMenuExportExceptionCsv = 9128;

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
  const char* settingKey;
  UINT defaultMods;
  UINT defaultVk;
  bool isGlobal;
};

constexpr ShortcutMeta kShortcutMeta[kShortcutCount] = {
    {L"识别剪贴板图片", "global_clipboard", MOD_CONTROL | MOD_WIN, 'V', true},
    {L"打开文件", "open", MOD_CONTROL, 'O', false},
    {L"粘贴剪贴板截图", "paste", MOD_CONTROL, 'V', false},
    {L"开始识别", "run", 0, VK_F5, false},
    {L"取消识别 / 关闭弹层", "cancel", 0, VK_ESCAPE, false},
    {L"导出 Excel", "export", MOD_CONTROL, 'S', false},
    {L"复制单元格 / 整张表格", "copy", MOD_CONTROL, 'C', false},
    {L"聚焦云端 Token 输入框", "token", MOD_CONTROL, 'T', false},
};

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

enum PreviewWheelMode {
  kPreviewWheelDocument = 0,
  kPreviewWheelCanvas = 1,
};

// Hit-test target IDs inside the Settings (设置) modal.
constexpr int kSetHitNone = 0;
constexpr int kSetHitClose = 1;
constexpr int kSetHitDone = 2;
constexpr int kSetHitResetAll = 3;
constexpr int kSetHitAutoCopyTsv = 4;
constexpr int kSetHitXlsxSmartTypes = 6;
constexpr int kSetHitXlsxVisualStyle = 7;
constexpr int kSetHitAutoCheckUpdate = 8;
constexpr int kSetHitNotifyWhenBackground = 9;

enum class BalloonClickAction {
  ShowMain = 0,
  OpenUpdate = 1,
};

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

enum class OfflineDialogPhase {
  Config,
  Running,
  Done,
  Error,
};

constexpr int kOffHitNone = 0;
constexpr int kOffHitClose = 1;
constexpr int kOffHitPrimary = 2;
constexpr int kOffHitSecondary = 3;
constexpr int kOffHitQuickBase = 10;   // 10..15: 6 quick-select preset buttons
constexpr int kOffHitFormatBase = 20;  // 20..21: Zip / Folder
constexpr int kOffHitModelBase = 100;  // 100..: individual model toggle rows

constexpr int kOffQuickCount = 6;
constexpr int kOffGroupCount = 5;

constexpr int kInpHitNone = 0;
constexpr int kInpHitPrimary = 1;
constexpr int kInpHitSecondary = 2;
constexpr int kInpHitClose = 3;
constexpr int kInpHitEdit = 4;
constexpr int kInpHitReveal = 5;
constexpr int kSetHitAutoRecognize = 13;
constexpr int kSetHitAutoCopyTsvBackground = 15;
constexpr int kSetHitPdfTextLayer = 16;
constexpr int kSetHitPdfMergePages = 17;
constexpr int kSetHitPdfStripNoise = 18;
constexpr int kSetHitOfflineExport = 19;
constexpr int kSetHitPdfRoiSupersample = 20;
constexpr int kSetHitXlsxVerifySums = 21;
constexpr int kSetHitTabBase = 50;          // 50..54: left nav tabs
constexpr int kSetHitCloseActionBase = 60;  // 60..62: 3-way segmented control
constexpr int kSetHitThemeModeBase = 70;    // 70..72: 3-way segmented control
constexpr int kSetHitCachePolicyBase = 80;  // 80..82: 3-way segmented control
constexpr int kSetHitPdfDpiBase = 90;       // 90..94: 5-way segmented control (150/200/300/600/自定义)
constexpr int kSetHitPreviewWheelBase = 95; // 95..96: 2-way segmented control (文档模式 / 画布模式)
constexpr int kSetHitEnhanceBase = 300;     // 300..313: granular enhance toggle cards
constexpr int kSetHitWatermarkTextFilter = 330;
constexpr int kSetHitPdfMaxEdgeBase = 340;  // 340..344: 5-way segmented control (自动/3200/5400/7200/自定义)
constexpr int kSetHitPdfTilingBase = 350;   // 350..352: 3-way segmented control (自动/强制/关闭)

struct EnhanceItemMeta {
  const wchar_t* shortLabel;
  const wchar_t* title;
  const wchar_t* subtitle;
  const char* settingKey;
  int group;  // 0: 裁切与几何校正, 1: 干扰与色彩清理, 2: 画质与扫描修复, 3: 识别与网格增强
  bool tr::EnhanceOptions::*field;
};

constexpr int kEnhanceGroupCount = 4;
constexpr const wchar_t* kEnhanceGroupTitles[kEnhanceGroupCount] = {
    L"裁切与几何校正",
    L"干扰与色彩清理",
    L"画质与扫描修复",
    L"识别与网格增强",
};

constexpr int kEnhanceItemCount = 14;
constexpr EnhanceItemMeta kEnhanceItems[kEnhanceItemCount] = {
    {L"去留白", L"纯色留白裁剪", L"裁掉四周占比 ≥ 8% 的纯色留白或壁纸，保留更高有效分辨率",
     "enhanceCropMargins", 0, &tr::EnhanceOptions::cropMargins},
    {L"去工具栏", L"去除窗口工具栏", L"裁掉截图顶部的深色浏览器或阅读器窗口工具栏",
     "enhanceStripWindowChrome", 0, &tr::EnhanceOptions::stripWindowChrome},
    {L"表格裁切", L"表格区域裁切", L"从杂乱页面或窗口截图中定位并裁出有线表格主体",
     "enhanceCropTableRoi", 0, &tr::EnhanceOptions::cropTableRoi},
    {L"透视矫正", L"四点透视矫正", L"检测倾斜拍摄的四边形表格并做透视拉平",
     "enhanceDewarpPerspective", 0, &tr::EnhanceOptions::dewarpPerspective},
    {L"轻微纠偏", L"轻微倾斜校正", L"基于霍夫直线检测 0.6°~15° 轻微倾斜并旋转拉正",
     "enhanceDeskew", 0, &tr::EnhanceOptions::deskew},
    {L"深色反色", L"深色模式反色", L"检测深色背景与浅色文字并反色为浅色底，适配本地模型",
     "enhanceInvertDarkMode", 1, &tr::EnhanceOptions::invertDarkMode},
    {L"去水印", L"水印去除", L"识别前擦除斜向平铺与大面积半透明水印，避免误读成文字",
     "enhanceWatermark", 1, &tr::EnhanceOptions::removeWatermark},
    {L"去红章", L"红色公章去除", L"擦除覆盖在表格上的红色圆形公章与银行印章，保留下方黑字",
     "enhanceRedStamp", 1, &tr::EnhanceOptions::removeRedStamp},
    {L"阴影匀光", L"扫描阴影匀光", L"估计局部纸面光照并消除拍照/扫描件阴影与灰底",
     "enhanceNormalizeScan", 2, &tr::EnhanceOptions::normalizeScan},
    {L"去噪点", L"复印噪点去除", L"选择性去除孤立椒盐噪点与复印黑点，不损伤笔画与细线",
     "enhanceDenoiseSpeckle", 2, &tr::EnhanceOptions::denoiseSpeckle},
    {L"褪色增强", L"褪色字迹增强", L"拉升热敏小票与淡印表格的字迹对比度",
     "enhanceBoostFadedInk", 2, &tr::EnhanceOptions::boostFadedInk},
    {L"模糊锐化", L"模糊图像锐化", L"对失焦或压缩发虚的图像做适度反锐化掩模增强",
     "enhanceSharpenBlurry", 2, &tr::EnhanceOptions::sharpenBlurry},
    {L"二次精识", L"低置信度二次识别", L"对置信度 < 0.85 的文本区域扩边、锐化并放大重识别",
     "enhanceRefineLowConf", 3, &tr::EnhanceOptions::refineLowConf},
    {L"彩色格线", L"彩色表格线检测", L"额外检测浅蓝、浅绿等低对比度彩色边框，改善跨线拆分与网格重建",
     "enhanceColorRules", 3, &tr::EnhanceOptions::colorRules},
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
constexpr UINT_PTR kDraftAutoSaveTimerId = 4;
constexpr UINT kModelIdleReleaseMs = 5 * 60 * 1000;  // free cached models after 5 min idle
constexpr UINT kDraftAutoSaveMs = 5000;              // debounced draft save tick (<= 30s max unsaved window)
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
constexpr int kCtrlEnhanceChipBase = 200;  // 200..213: direct 1-click enhance toggle chips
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
constexpr int kCtrlSidebarToggle = 158;        // title-bar toggle to collapse/expand left sidebar
constexpr int kCtrlComboQuickMode = 159;       // plain-language recognition mode picker
constexpr int kCtrlToggleAutoEnhance = 160;    // plain-language smart image enhancement toggle
constexpr int kCtrlToggleAutoRec = 161;        // quick toggle: auto-recognize on file load
constexpr int kCtrlAdvancedToggle = 162;       // collapsible accordion button for expert model controls
constexpr int kCtrlResultRunNow = 163;         // centered CTA button in result card when ready to run
constexpr int kCtrlEditToggle = 164;           // toggle interactive image cleanup toolbar
constexpr int kCtrlConvertDocx = 299;          // convert PDF / complex document to Word (.docx)
constexpr int kCtrlEditModeSmart = 165;        // smart erase brush mode (default)
constexpr int kCtrlEditModeErase = 166;        // hard paper-fill eraser mode
constexpr int kCtrlEditModeCrop = 167;         // crop & rotate mode
constexpr int kCtrlEditModePickWm = 168;       // user watermark sampler ("选水印") mode
constexpr int kCtrlEditAutoRed = 170;          // 1-click channel-recovery red stamp removal
constexpr int kCtrlEditAutoWm = 171;           // 1-click light/gray watermark removal
constexpr int kCtrlEditRotate = 172;           // rotate image 90 deg clockwise
constexpr int kCtrlEditCropApply = 173;        // apply crop & exit crop mode
constexpr int kCtrlEditCropCancel = 174;       // cancel crop edits
constexpr int kCtrlEditUndo = 176;             // undo last cleanup edit (Ctrl+Z)
constexpr int kCtrlEditReset = 177;            // reset all interactive edits
constexpr int kCtrlEditPdfAll = 178;           // apply cleanup settings to all PDF pages
constexpr int kCtrlTableUndo = 179;            // undo last table result edit (Ctrl+Z)
constexpr int kCtrlTableRedo = 180;            // redo table result edit (Ctrl+Y / Ctrl+Shift+Z)
constexpr int kCtrlTableReset = 181;           // restore table to initial recognition result
constexpr int kCtrlLayoutToggle = 182;         // toggle interactive visual layout editor (P3)
constexpr int kCtrlLayoutAuto = 183;           // auto-detect layout boxes on current page
constexpr int kCtrlLayoutKindBase = 184;       // 184..190: text/title/table/formula/chart/image/ignore
constexpr int kCtrlLayoutKindCount = 7;
constexpr int kCtrlLayoutDelete = 191;         // delete selected layout box
constexpr int kCtrlLayoutUndo = 192;           // undo last layout box edit
constexpr int kCtrlLayoutClear = 193;          // clear layout boxes on current page
constexpr int kCtrlLayoutExport = 194;         // convert document to Word using curated layout boxes
constexpr int kCtrlTableNextSuspicious = 195;  // jump to next low-confidence / sum-mismatch cell (F8)

// Unified Fluent UI design tokens
constexpr float kGridGutterW = 42.0f;
constexpr float kGridColHeaderH = 26.0f;
constexpr float kGridFormulaBarH = 32.0f;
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

// User settings and DPAPI-encrypted secrets live in a portable JSON file beside the exe.
constexpr const wchar_t* kSettingsFileName = L"settings.json";
constexpr const char* kTokenValue = "CloudToken";
constexpr const char* kTencentIdValue = "TencentSecretId";
constexpr const char* kTencentKeyValue = "TencentSecretKey";
constexpr const char* kDpapiPrefix = "dpapi:";
constexpr unsigned char kDpapiEntropyBytes[] = "Snap2Excel-PP::settings.json::v1";

std::mutex& settingsFileMutex() {
  static std::mutex mu;
  return mu;
}

std::wstring settingsFilePath() { return tr::exeDir() + L"\\" + kSettingsFileName; }

nlohmann::json readJsonObjectFile(const std::wstring& path, bool* ok = nullptr) {
  if (ok) *ok = false;
  std::string raw;
  if (!tr::readFileBytes(path, raw) || raw.empty()) return nlohmann::json::object();
  if (raw.size() >= 3 && (unsigned char)raw[0] == 0xEF && (unsigned char)raw[1] == 0xBB &&
      (unsigned char)raw[2] == 0xBF) {
    raw.erase(0, 3);
  }
  auto j = nlohmann::json::parse(raw, nullptr, /*allow_exceptions=*/false);
  if (j.is_discarded() || !j.is_object()) return nlohmann::json::object();
  if (ok) *ok = true;
  return j;
}

nlohmann::json readSettingsJsonLocked() {
  return readJsonObjectFile(settingsFilePath());
}

bool writeSettingsJsonLocked(const nlohmann::json& j) {
  const std::string text = j.dump(2) + "\n";
  const std::wstring target = settingsFilePath();
  // REL-02: never overwrite a settings.json written by a newer schema version (> 2).
  {
    const auto existing = readSettingsJsonLocked();
    if (existing.contains("version") && existing["version"].is_number_integer() &&
        existing["version"].get<int>() > 2) {
      return false;
    }
    // Back up v1 settings once before upgrading to v2.
    if (existing.contains("version") && existing["version"].is_number_integer() &&
        existing["version"].get<int>() == 1) {
      const std::wstring bak = target + L".v1.bak";
      if (GetFileAttributesW(bak.c_str()) == INVALID_FILE_ATTRIBUTES) {
        CopyFileW(target.c_str(), bak.c_str(), TRUE);
      }
    }
  }
  return tr::atomic_io::writeFileBytesAtomic(tr::narrowUtf8(target), text.data(), text.size());
}

std::string loadSecret(const char* valueName) {
  std::string encoded;
  {
    std::lock_guard<std::mutex> lock(settingsFileMutex());
    const auto j = readSettingsJsonLocked();
    const auto itSecrets = j.find("secrets");
    if (itSecrets == j.end() || !itSecrets->is_object()) return {};
    const auto itVal = itSecrets->find(valueName);
    if (itVal == itSecrets->end() || !itVal->is_string()) return {};
    encoded = itVal->get<std::string>();
  }
  const size_t prefixLen = std::strlen(kDpapiPrefix);
  if (encoded.size() <= prefixLen || encoded.compare(0, prefixLen, kDpapiPrefix) != 0) return {};
  const char* b64 = encoded.c_str() + prefixLen;
  const DWORD b64Len = (DWORD)(encoded.size() - prefixLen);
  DWORD binLen = 0;
  if (!CryptStringToBinaryA(b64, b64Len, CRYPT_STRING_BASE64, nullptr, &binLen, nullptr, nullptr) ||
      binLen == 0) {
    return {};
  }
  std::vector<BYTE> blob(binLen);
  if (!CryptStringToBinaryA(b64, b64Len, CRYPT_STRING_BASE64, blob.data(), &binLen, nullptr,
                            nullptr)) {
    return {};
  }
  DATA_BLOB in{binLen, blob.data()};
  DATA_BLOB entropy{(DWORD)(sizeof(kDpapiEntropyBytes) - 1),
                    const_cast<BYTE*>(kDpapiEntropyBytes)};
  DATA_BLOB out{};
  if (!CryptUnprotectData(&in, nullptr, &entropy, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN,
                          &out)) {
    return {};
  }
  std::string secret((const char*)out.pbData, out.cbData);
  SecureZeroMemory(out.pbData, out.cbData);
  LocalFree(out.pbData);
  return secret;
}

bool saveSecret(const char* valueName, const std::string& secret) {
  std::lock_guard<std::mutex> lock(settingsFileMutex());
  nlohmann::json j = readSettingsJsonLocked();
  j["version"] = 1;
  if (!j.contains("secrets") || !j["secrets"].is_object()) {
    j["secrets"] = nlohmann::json::object();
  }
  if (secret.empty()) {
    j["secrets"].erase(valueName);
  } else {
    DATA_BLOB in{(DWORD)secret.size(), (BYTE*)secret.data()};
    DATA_BLOB entropy{(DWORD)(sizeof(kDpapiEntropyBytes) - 1),
                      const_cast<BYTE*>(kDpapiEntropyBytes)};
    DATA_BLOB out{};
    if (!CryptProtectData(&in, L"Snap2Excel-PP Secret", &entropy, nullptr, nullptr,
                          CRYPTPROTECT_UI_FORBIDDEN, &out)) {
      return false;
    }
    DWORD b64Len = 0;
    const DWORD flags = CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF;
    if (!CryptBinaryToStringA(out.pbData, out.cbData, flags, nullptr, &b64Len) || b64Len == 0) {
      LocalFree(out.pbData);
      return false;
    }
    std::string b64(b64Len, '\0');
    if (!CryptBinaryToStringA(out.pbData, out.cbData, flags, b64.data(), &b64Len)) {
      LocalFree(out.pbData);
      return false;
    }
    LocalFree(out.pbData);
    b64.resize(b64Len);
    j["secrets"][valueName] = std::string(kDpapiPrefix) + b64;
  }
  return writeSettingsJsonLocked(j);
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
  if (dpi == 150) return 0;
  if (dpi == 200) return 1;
  if (dpi == 300) return 2;
  if (dpi == 600) return 3;
  return 4;  // custom
}

int segIndexToPdfDpi(int idx) {
  if (idx == 0) return 150;
  if (idx == 1) return 200;
  if (idx == 2) return 300;
  if (idx == 3) return 600;
  return 200;
}

int pdfMaxEdgeToSegIndex(int maxEdge) {
  if (maxEdge <= 0) return 0;
  if (maxEdge == 3200) return 1;
  if (maxEdge == 5400) return 2;
  if (maxEdge == 7200) return 3;
  return 4;  // custom
}

int segIndexToPdfMaxEdge(int idx) {
  if (idx == 1) return 3200;
  if (idx == 2) return 5400;
  if (idx == 3) return 7200;
  return 0;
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
  PanelLeft,
  Sparkles,
  Eraser,
  Crop,
  RotateCw,
  Undo,
  Redo,
  Stamp,
  Compare,
  Eyedropper,
};

struct ExportOptionMeta {
  const wchar_t* title;
  const wchar_t* subtitle;
  IconKind icon;
  const wchar_t* shortcutKey;
};

constexpr ExportOptionMeta kExportOptions[kExportOptionCount] = {
    {L"复制表格", L"复制到剪贴板，可直接粘贴到 Excel / WPS", IconKind::Copy, L"1"},
    {L"写入 WPS", L"直接写入当前 WPS 工作表并自动调整列宽", IconKind::Spreadsheet, L"2"},
    {L"导出 Excel", L"保存为标准 Excel (.xlsx) 工作簿文件", IconKind::Export, L"3"},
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
  bool inSidebarScroll = false;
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
  D2D1_RECT_F modelCardViewport{};
  float modelOptionsDividerY = 0.0f;
  D2D1_RECT_F infoBar{};
  D2D1_RECT_F previewCard{};
  D2D1_RECT_F previewHeader{};
  D2D1_RECT_F previewPdfBar{};
  D2D1_RECT_F previewPdfRangeLabel{};
  D2D1_RECT_F previewEditBar{};
  D2D1_RECT_F previewLayoutBar{};
  D2D1_RECT_F previewLayoutHint{};
  D2D1_RECT_F previewEditModeTrack{};
  D2D1_RECT_F previewEditTolLabel{};
  D2D1_RECT_F previewEditSlider{};
  D2D1_RECT_F previewEditBrushBadge{};
  D2D1_RECT_F previewEditHint{};
  float previewEditDiv1X = 0.0f;
  float previewEditDiv2X = 0.0f;
  D2D1_RECT_F previewComparePill{};
  D2D1_RECT_F previewSmartBanner{};
  D2D1_RECT_F previewSmartApplyBtn{};
  D2D1_RECT_F previewSmartCloseBtn{};
  D2D1_RECT_F previewCanvas{};
  D2D1_RECT_F previewClickZone{};
  D2D1_RECT_F previewZoomDock{};
  D2D1_RECT_F previewPageDock{};
  float previewActionDividerX = 0.0f;
  D2D1_RECT_F splitter{};
  D2D1_RECT_F tableCard{};
  D2D1_RECT_F tableHeader{};
  D2D1_RECT_F tableFormulaBar{};
  D2D1_RECT_F tableNameBox{};
  D2D1_RECT_F tableFormulaInput{};
  D2D1_RECT_F tableBody{};
  D2D1_RECT_F tableFooter{};
  D2D1_RECT_F tableZoomDock{};
  D2D1_RECT_F quickModeHint{};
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
    w = h = 0;
    surfaceDpi = 0.0f;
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
  bool forceWarpRender = false;
  bool usingWarpRender = false;
  int consecutivePaintFailures = 0;
  int consecutivePopupPaintFailures = 0;
  bool needReloadPreviewAfterDeviceReset = false;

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
  IDWriteTextFormat* fmtCellZoomRight = nullptr;
  float cachedTableFontZoom = 0.0f;
  IDWriteTextFormat* fmtCaption = nullptr;
  IDWriteTextFormat* fmtCaptionWrapCenter = nullptr;
  IDWriteTextFormat* fmtMicro = nullptr;
  IDWriteInlineObject* ellipsisSign = nullptr;

  // WIC & Preview Image
  IWICImagingFactory* wic = nullptr;
  ID2D1Bitmap* previewBmp = nullptr;
  std::wstring imagePath;
  std::vector<std::wstring> batchQueue;   // multi-file / folder batch recognition queue
  std::wstring tempClipboardFile;
  struct PdfCachedPage {
    int pageIndex = 0;
    ID2D1Bitmap* bmp = nullptr;
    UINT pixelW = 0;
    UINT pixelH = 0;
  };
  static constexpr size_t kMaxPdfPreviewCache = 4;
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
  bool previewZoomExpanded = false;
  bool tableZoomExpanded = false;
  float previewPanX = 0.0f, previewPanY = 0.0f;
  bool panningPreview = false;
  bool middlePanDragged = false;
  POINT panStartPt{};
  float panStartX = 0.0f, panStartY = 0.0f;
  D2D1_RECT_F previewVThumbRect{};
  bool previewVThumbHot = false;
  bool previewVThumbDown = false;
  float previewVThumbDragOff = 0.0f;

  enum class EditTool {
    Pan = 0,
    SmartBrush = 1,
    PickWatermark = 2,
    EraseBrush = 3,
    Crop = 4,
  };
  enum class CropDragMode { None = 0, NewBox, Move, TL, TR, BL, BR, Left, Right, Top, Bottom };
  bool editBarOpen = false;
  bool editCompareHolding = false;
  bool compareSplitMode = false;
  bool compareSplitDragging = false;
  float compareSplitX = 0.5f;  // normalized [0.05..0.95] vertical curtain position on image
  bool comparePillHot = false;
  EditTool editTool = EditTool::Pan;
  float editBrushRadiusNorm = 0.026f;
  tr::ImageCleanupConfig imageCleanup;
  tr::ImageCleanupConfig cropBackupConfig;
  bool hasCropBackup = false;
  std::vector<tr::ImageCleanupConfig> editUndoStack;
  tr::CleanupPrecompCache previewCleanupCache;
  tr::SmartCleanupSuggestion smartHint;
  // Contextual floating banner after a SmartBrush stroke or initial interference detection
  enum class SmartBannerKind { None = 0, AutoDetected, RedStamp, ColorSample, Watermark, Notice };
  SmartBannerKind smartBannerKind = SmartBannerKind::None;
  tr::ColorSample smartBannerSample{};
  tr::WatermarkSample smartBannerWmSample{};
  std::wstring smartBannerText;
  bool smartBannerApplyHot = false;
  bool smartBannerCloseHot = false;
  cv::Mat previewRawBgr;
  ID2D1Bitmap* previewOrigWorkBmp = nullptr;
  ID2D1Bitmap* previewEditedBmp = nullptr;
  uint64_t origWorkBmpKey = 0;

  // Background cleanup worker (zero UI-thread stalls on cleanup open, slider drag, and edits)
  struct CleanupAsyncJob {
    uint64_t gen = 0;
    cv::Mat rawBgr;
    tr::ImageCleanupConfig cfg;
    int maxTex = 16384;
    bool detectOnly = false;
    bool applyCrop = false;
    bool resetViewAfter = false;
    bool clearCacheOnly = false;
  };
  struct CleanupAsyncResult {
    uint64_t gen = 0;
    bool detectOnly = false;
    bool resetViewAfter = false;
    bool cacheOk = false;
    bool ranAutoDetect = false;
    tr::CleanupPrecompCache cacheSnapshot;
    tr::SmartCleanupSuggestion smartHint;
    cv::Mat cleanedBgr;
    cv::Mat origWorkBgr;
    uint64_t origWorkKey = 0;
  };
  std::mutex cleanupMtx;
  std::condition_variable cleanupCv;
  std::thread cleanupWorker;
  bool cleanupWorkerStarted = false;
  bool cleanupWorkerStop = false;
  bool cleanupHasPending = false;
  CleanupAsyncJob cleanupPendingJob;
  uint64_t cleanupJobGen = 0;
  bool editingStroke = false;
  bool rightRestoringStroke = false;
  bool editingCrop = false;
  CropDragMode cropDragMode = CropDragMode::None;
  D2D1_RECT_F cropOrigBox{};
  D2D1_POINT_2F cropStartNorm{};
  bool editSliderDragging = false;
  bool editSliderHot = false;
  bool spacePanActive = false;
  D2D1_POINT_2F previewHoverDip{};
  bool previewHoverInImg = false;

  // Interactive visual layout editor ("版面校对", P3)
  struct LayoutDetectAsyncResult {
    int pageIndex = 0;
    std::vector<tr::DocLayoutBox> boxes;
    std::wstring error;
    bool ok = false;
  };
  bool layoutBarOpen = false;
  bool layoutDetecting = false;
  std::vector<tr::DocLayoutBox> docLayoutBoxes;
  std::vector<std::vector<tr::DocLayoutBox>> layoutUndoStack;
  int selectedLayoutBox = -1;
  std::string activeLayoutDrawKind = "table";
  bool layoutDragging = false;
  CropDragMode layoutDragMode = CropDragMode::None;
  D2D1_RECT_F layoutOrigBox{};
  D2D1_POINT_2F layoutStartNorm{};
  std::thread layoutWorker;
  std::atomic<bool> layoutCancel{false};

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
  BalloonClickAction lastBalloonAction = BalloonClickAction::ShowMain;
  ITaskbarList3* taskbarList = nullptr;
  UINT taskbarCreatedMsg = 0;
  int lastTaskbarPct = -2;
  ProgressPhase lastTaskbarPhase = ProgressPhase::None;
  bool taskbarErrorState = false;
  bool hotkeyRegistered = false;
  ShortcutBinding shortcuts[kShortcutCount]{};  // configurable, persisted to settings.json
  bool autoCopyTsv = false;               // copy TSV after an in-window recognition
  bool autoCopyTsvBackground = false;     // legacy mirror of backgroundAction == kBgActionCopyTsv
  int backgroundAction = kBgActionPopup;  // 0 = popup, 1 = auto copy TSV, 2 = auto send to WPS
  bool autoRecognize = false;             // start recognition automatically after loading an image
  bool sidebarCollapsed = true;           // hide left config sidebar by default for full 2-pane view
  bool advancedExpanded = false;          // expand expert model/device/enhance controls in sidebar
  bool windowPlacementValid = false;      // persisted main window geometry
  int windowX = 0;
  int windowY = 0;
  int windowW = 1360;
  int windowH = 820;
  bool windowMaximized = false;
  std::string ocrSource;                  // persisted kCtrlComboSource dir (empty = config default)
  std::string structureModel;             // persisted kCtrlComboStruct dir
  std::string detModel;                   // persisted kCtrlComboDet dir
  std::string recModel;                   // persisted kCtrlComboRec dir
  tr::EnhanceOptions enhance;             // granular capture enhancements
  tr::TableAlgorithm tableAlgorithm = tr::TableAlgorithm::Auto;  // 0=self, 1=basic, 2=standard, 3=advanced, 4=auto
  tr::VlmDevice vlmDevice = tr::VlmDevice::Auto;                   // 0=auto, 1=gpu, 2=cpu
  tr::OcrDevice ocrDevice = tr::OcrDevice::Auto;                   // 0=auto, 1=gpu, 2=cpu
  bool xlsxSmartTypes = false;            // write numbers/currencies/dates as native Excel values
  bool xlsxVisualStyle = false;           // restore source fills/colors/borders/diagonal/freeze/print
  bool xlsxVerifySums = false;            // verify subtotal/total rows & flag mismatches
  bool xlsxWriteSumFormulas = true;       // REV-03: separate toggle for emitting =SUM(...) on exact matches
  bool strictOfflineMode = false;         // PRIV-01: forbid update checks, auto model downloads, and cloud OCR
  bool autoSaveDrafts = true;             // SAVE-02: local crash-recovery drafts (honors sensitive policy)
  bool allowSensitiveDrafts = false;      // SAVE-02: default false for encrypted PDFs & cloud OCR
  bool settingsReadOnlyNewerSchema = false;  // REL-02: refuse overwriting unknown newer settings schema
  std::string cloudConsentAckKey;         // PRIV-01: session-approved provider + scope key
  int closeAction = kCloseAsk;            // 0=ask, 1=minimize to tray, 2=exit directly
  int themeMode = kThemeFollowSystem;     // 0=system, 1=light, 2=dark
  int modelCachePolicy = kModelCacheIdle5Min;  // 0=release immediately, 1=5 min, 2=resident
  bool autoCheckUpdate = true;            // check GitHub updates automatically on startup
  bool notifyWhenBackground = true;       // system notifications when window is not in foreground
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
  D2D1_RECT_F settingsXlsxSumsRect{};
  // Tab 1: 图像增强 (scrollable list grouped into 4 categories)
  D2D1_RECT_F settingsEnhanceViewport{};
  D2D1_RECT_F settingsEnhanceGroupRects[kEnhanceGroupCount]{};
  D2D1_RECT_F settingsEnhanceRects[kEnhanceItemCount]{};
  D2D1_RECT_F settingsWatermarkFilterRect{};
  std::string watermarkTextFilter;
  float settingsEnhanceScrollY = 0.0f;
  float settingsEnhanceMaxScrollY = 0.0f;
  // Tab 2: PDF 文档
  D2D1_RECT_F settingsPdfViewport{};
  D2D1_RECT_F settingsPdfSecRects[2]{};
  float settingsPdfScrollY = 0.0f;
  float settingsPdfMaxScrollY = 0.0f;
  D2D1_RECT_F settingsPdfTextLayerRect{};
  D2D1_RECT_F settingsPdfMergeRect{};
  D2D1_RECT_F settingsPdfStripNoiseRect{};
  D2D1_RECT_F settingsPdfDpiCardRect{};
  D2D1_RECT_F settingsPdfDpiSegRects[5]{};
  D2D1_RECT_F settingsPdfMaxEdgeCardRect{};
  D2D1_RECT_F settingsPdfMaxEdgeSegRects[5]{};
  D2D1_RECT_F settingsPdfTilingCardRect{};
  D2D1_RECT_F settingsPdfTilingSegRects[3]{};
  D2D1_RECT_F settingsPdfRoiSupersampleRect{};
  // Tab 3: 快捷键
  D2D1_RECT_F settingsFieldRects[kShortcutCount]{};
  D2D1_RECT_F settingsClearRects[kShortcutCount]{};
  // Tab 4: 常规
  int previewWheelMode = kPreviewWheelDocument;
  D2D1_RECT_F settingsGeneralViewport{};
  D2D1_RECT_F settingsGeneralSecRects[3]{};
  float settingsGeneralScrollY = 0.0f;
  float settingsGeneralMaxScrollY = 0.0f;
  D2D1_RECT_F settingsCloseCardRect{};
  D2D1_RECT_F settingsCloseSegRects[3]{};
  D2D1_RECT_F settingsThemeCardRect{};
  D2D1_RECT_F settingsThemeSegRects[3]{};
  D2D1_RECT_F settingsPreviewWheelCardRect{};
  D2D1_RECT_F settingsPreviewWheelSegRects[2]{};
  D2D1_RECT_F settingsCacheCardRect{};
  D2D1_RECT_F settingsCacheSegRects[3]{};
  D2D1_RECT_F settingsAutoUpdateRect{};
  D2D1_RECT_F settingsNotifyBgRect{};
  D2D1_RECT_F settingsOfflineCardRect{};
  D2D1_RECT_F settingsOfflineBtnRect{};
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
  std::vector<std::vector<tr::CellAlign>> aligns;  // per-cell horizontal alignment overrides
  std::vector<std::vector<float>> cellConf;        // per-cell raw OCR confidence (-1 = unknown; read-only)
  std::vector<std::vector<tr::CellNormRect>> cellBoxes;  // per-cell normalized [0..1] source rects
  std::vector<std::vector<tr::proofread::CellProofreadMeta>> cellMeta;  // REV-02: unified per-cell metadata
  std::vector<std::vector<std::vector<tr::proofread::CellProofreadMeta>>> tableMetas;  // per-table isolated metadata
  std::vector<std::vector<bool>> cellSumMismatch;  // per-cell financial subtotal mismatch flags
  tr::proofread::SheetProofreadReport activeProofreadReport;  // REV-01 single source of truth
  int suspiciousCellCount = 0;                     // active sheet deduplicated flagged count
  int workbookSuspiciousCount = 0;                 //全工作簿待复核数

  // SAVE-01 / SAVE-02: document revision, task generation, re-recognition backup & draft recovery
  uint64_t docSessionId = 0;
  uint64_t activeTaskGen = 0;
  uint64_t currentWorkspaceRev = 0;
  uint64_t savedWorkspaceRev = 0;
  bool activeDocSensitive = false;
  bool activeDocClipboard = false;
  std::string activeSourceFingerprint;
  std::wstring draftSessionPath;
  ULONGLONG lastDraftSaveTick = 0;
  ULONGLONG firstDirtyTick = 0;
  bool draftDirty = false;
  bool draftSaveFailed = false;
  bool hasPendingRetryBackup = false;
  std::vector<tr::TableResult> retryBackupTables;
  std::vector<std::vector<std::vector<tr::proofread::CellProofreadMeta>>> retryBackupMetas;
  int retryBackupActiveTable = 0;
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
  int selEndRow = -1, selEndCol = -1;
  enum class GridDragMode { None, SelectCells, SelectRows, SelectCols, FillHandle, ResizeCol, ResizeRow };
  GridDragMode gridDrag = GridDragMode::None;
  int fillEndRow = -1, fillEndCol = -1;
  int resizeIndex = -1;
  float resizeStartDip = 0.0f;
  float resizeStartSize = 0.0f;
  bool resizePushedUndo = false;
  D2D1_RECT_F fillHandleRect{};

  // Inline Excel-like cell editor + formula bar editing state
  struct CellTextState {
    std::wstring text;
    int caret = 0;
    int selAnchor = 0;
  };
  bool cellEditing = false;
  bool cellEditInFormulaBar = false;
  int editRow = -1, editCol = -1;
  std::wstring editText;
  std::wstring editOriginalText;
  std::wstring imeCompStr;
  int editCaret = 0;
  int editSelAnchor = 0;
  bool editDraggingText = false;
  float formulaScrollX = 0.0f;
  D2D1_RECT_F activeCellEditorRect{};
  std::vector<CellTextState> cellEditUndoStack;
  std::vector<CellTextState> cellEditRedoStack;

  // Per-table Undo / Redo history for cell edits & structural changes
  struct TableEditHistory {
    tr::table_edit::TableSnapshot original;
    bool hasOriginal = false;
    std::vector<tr::table_edit::TableSnapshot> undoStack;
    std::vector<tr::table_edit::TableSnapshot> redoStack;
  };
  std::vector<tr::table_edit::TableSnapshot> tableUndoStack;
  std::vector<tr::table_edit::TableSnapshot> tableRedoStack;
  std::vector<TableEditHistory> tableHistories;
  D2D1_RECT_F vThumbRect{}, hThumbRect{};
  bool vThumbHot = false, vThumbDown = false;
  bool hThumbHot = false, hThumbDown = false;
  float thumbDragOffset = 0.0f;
  float sidebarScrollY = 0.0f;
  float sidebarMaxScrollY = 0.0f;
  D2D1_RECT_F sidebarThumbRect{};
  bool sidebarThumbHot = false, sidebarThumbDown = false;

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
  std::thread docxWorker;
  std::atomic<bool> docxCancel{false};
  bool docxConverting = false;
  bool wpsReturnToTray = false;
  std::wstring modelsDir;
  std::wstring autoExportPath;
  bool autoCopyAndExit = false;           // CLI --copy / --copy-tsv: copy TSV and exit
  bool persistSettings = true;

  // Lightweight non-activating floating HUD for background recognition progress/status
  // (stays visible even when Windows Focus Assist suppresses system tray balloons).
  HWND hudHwnd = nullptr;
  std::wstring hudTitle;
  std::wstring hudDetail;
  bool hudError = false;

  // Persistent recognizer so repeat runs skip the 1.4-2.2 s model load. Guarded by
  // recMutex; rebuilt when the selected models or backend change, released after a
  // period of inactivity to give the memory back.
  std::unique_ptr<tr::Recognizer> cachedRec;
  tr::ModelDirs cachedDirs;
  std::mutex recMutex;

  // GitHub software update worker + interactive update dialog state.
  std::thread updater;
  std::atomic<bool> updateCancel{false};
  bool updateChecking = false;
  bool updateDownloading = false;
  bool updateManualCheck = false;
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

  // One-click offline portable package builder worker + modal state.
  std::thread offlineWorker;
  std::atomic<bool> offlineCancel{false};
  bool offlineRunning = false;
  bool offlineDialogOpen = false;
  OfflineDialogPhase offlinePhase = OfflineDialogPhase::Config;
  tr::OfflineOutputFormat offlineFormat = tr::OfflineOutputFormat::Zip;
  std::vector<tr::OfflineModelItem> offlineModelItems;
  std::vector<bool> offlineModelChecked;
  tr::OfflinePlan offlineCurrentPlan{};
  int offlineActiveQuick = 0;  // 0..4 when matching a quick preset, -1 when custom
  int offlineDialogHot = kOffHitNone;
  int offlineDialogDown = kOffHitNone;
  D2D1_RECT_F offlineDialogRect{};
  D2D1_RECT_F offlineDialogCloseBtn{};
  D2D1_RECT_F offlineQuickRects[kOffQuickCount]{};
  D2D1_RECT_F offlineModelViewport{};
  D2D1_RECT_F offlineGroupHeaderRects[kOffGroupCount]{};
  std::vector<D2D1_RECT_F> offlineModelRowRects;
  float offlineModelScrollY = 0.0f;
  float offlineModelMaxScrollY = 0.0f;
  D2D1_RECT_F offlineFormatSegRects[2]{};
  D2D1_RECT_F offlineDialogPrimaryBtn{};
  D2D1_RECT_F offlineDialogSecondaryBtn{};
  int offlineProgressPct = -1;
  float animOfflineProgressPct = 0.0f;
  float offlineSpinPhase = 0.0f;
  std::wstring offlineProgressStage;
  std::wstring offlineOutputPath;
  long long offlineOutputBytes = 0;
  int offlineFileCount = 0;
  std::wstring offlineErrorMessage;

  Layout layout{};

  ~AppState() {
    if (worker.joinable()) {
      cancel = true;
      worker.join();
    }
    if (wpsWriter.joinable()) wpsWriter.join();
    docxCancel.store(true);
    if (docxWorker.joinable()) docxWorker.join();
    layoutCancel.store(true);
    if (layoutWorker.joinable()) layoutWorker.join();
    updateCancel = true;
    if (updater.joinable()) updater.join();
    offlineCancel = true;
    if (offlineWorker.joinable()) offlineWorker.join();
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
    release(fmtCellZoomRight);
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
    release(previewOrigWorkBmp);
    release(previewEditedBmp);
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
    {L"自动（GPU 协同 / CPU 回退）", L"auto", true},
    {L"GPU 加速（CUDA / DirectML / OpenVINO）", L"gpu", false},
    {L"仅 CPU", L"cpu", false},
};
const std::vector<ModelChoice> g_quickModeChoices = {
    {L"自动选择（默认推荐）", L"auto", true},
    {L"内置引擎（PP-OCR）", L"self", false},
    {L"MinerU 基础版", L"mineru", false},
    {L"MinerU2.5 标准版", L"mineru-standard", false},
    {L"MinerU2.5 增强版", L"mineru-advanced", false},
    {L"百度云端（PP-OCR）", L"cloud-baidu", false},
    {L"腾讯云端（表格识别）", L"cloud-tencent", false},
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
void loadBatchPaths(const std::vector<std::wstring>& paths);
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
void showTrayBalloon(const std::wstring& title, const std::wstring& msg,
                     DWORD infoFlags = NIIF_INFO,
                     BalloonClickAction clickAction = BalloonClickAction::ShowMain);
void showStatusHud(const std::wstring& title, const std::wstring& detail, bool isError = false,
                   int autoHideMs = 0);
void hideStatusHud();
bool isAppInForeground();
void updateTaskbarAndTitleProgress();
void clearTaskbarErrorState();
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
    canAccept_ = extractSupportedPaths(pDataObj, nullptr);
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
    std::vector<std::wstring> paths;
    bool ok = extractSupportedPaths(pDataObj, &paths);
    if (pdwEffect) *pdwEffect = ok ? DROPEFFECT_COPY : DROPEFFECT_NONE;
    if (g) {
      g->dragOver = false;
      if (ok && !g->busy) {
        loadBatchPaths(paths);
        if (g->autoRecognize && !g->imagePath.empty()) startRecognition();
      } else if (ok && g->busy) {
        setInfoBar(InfoSeverity::Warning, L"正在识别中，请先取消或等待当前任务完成。");
      } else {
        setInfoBar(InfoSeverity::Warning,
                   L"不支持的文件格式，请拖入 PNG / JPG / BMP / WebP / TIFF 图片、PDF 文档或包含它们的文件夹。");
      }
      InvalidateRect(g->hwnd, nullptr, FALSE);
    }
    return S_OK;
  }

 private:
  bool extractSupportedPaths(IDataObject* pDataObj, std::vector<std::wstring>* outPaths) {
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
        if (len == 0) continue;
        std::wstring p(len + 1, L'\0');
        DragQueryFileW(hDrop, i, p.data(), len + 1);
        p.resize(len);
        const DWORD attr = GetFileAttributesW(p.c_str());
        if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) {
          std::vector<std::wstring> dirFiles;
          WIN32_FIND_DATAW fd{};
          std::wstring pattern = p;
          if (!pattern.empty() && pattern.back() != L'\\' && pattern.back() != L'/') {
            pattern.push_back(L'\\');
          }
          HANDLE hf = FindFirstFileW((pattern + L"*").c_str(), &fd);
          if (hf != INVALID_HANDLE_VALUE) {
            do {
              if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
              std::wstring full = pattern + fd.cFileName;
              if (isSupportedImagePath(full)) dirFiles.push_back(std::move(full));
            } while (FindNextFileW(hf, &fd));
            FindClose(hf);
          }
          std::sort(dirFiles.begin(), dirFiles.end());
          if (!dirFiles.empty()) {
            found = true;
            if (!outPaths) break;
            for (auto& df : dirFiles) outPaths->push_back(std::move(df));
          }
        } else if (isSupportedImagePath(p)) {
          found = true;
          if (!outPaths) break;
          outPaths->push_back(std::move(p));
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
void clearPdfPreviewCache();
void stopPdfPreviewRender();
void startPdfPageRender(int pageIndex);
void ensureWic();

bool isDeviceLostHr(HRESULT hr) {
  return hr == D2DERR_RECREATE_TARGET || hr == DXGI_ERROR_DEVICE_REMOVED ||
         hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_DEVICE_HUNG ||
         hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR;
}

void discardDeviceResources(const char* reason, HRESULT hr, bool fallbackToWarp) {
  HRESULT removedReason = S_OK;
  if (g->d3dDevice) {
    removedReason = g->d3dDevice->GetDeviceRemovedReason();
  }
  if (fallbackToWarp) {
    g->forceWarpRender = true;
  }
  TR_LOG_WARN("gui",
              "discarding graphics device reason=%s hr=0x%08lx removed=0x%08lx warp_next=%d",
              reason ? reason : "unknown", (unsigned long)hr, (unsigned long)removedReason,
              g->forceWarpRender ? 1 : 0);

  stopPdfPreviewRender();
  clearPdfPreviewCache();
  release(g->previewEditedBmp);
  release(g->previewOrigWorkBmp);
  g->origWorkBmpKey = 0;
  if (g->previewBmp) {
    release(g->previewBmp);
    if (!g->imagePath.empty()) {
      g->needReloadPreviewAfterDeviceReset = true;
    }
  } else if (!g->imagePath.empty() && (g->imgPixelW > 0 || g->pdfPageCount > 0)) {
    g->needReloadPreviewAfterDeviceReset = true;
  }

  g->popupSurface.releaseAll();

  if (g->dc) g->dc->SetTarget(nullptr);
  release(g->backBufferBmp);
  release(g->swapChain);
  release(g->brush);
  release(g->roundStroke);
  release(g->dashStroke);
  release(g->dcompVisual);
  release(g->dcompTarget);
  release(g->dcompDevice);
  release(g->dc);
  release(g->d2dDevice);
  release(g->d2dFactory);
  release(g->dxgiFactory);
  release(g->dxgiDevice);
  release(g->d3dDevice);

  g->surfaceW = g->surfaceH = 0;
  g->surfaceDpi = 0.0f;
  g->usingWarpRender = false;
}

void createDeviceResources() {
  if (g->d3dDevice) {
    HRESULT removed = g->d3dDevice->GetDeviceRemovedReason();
    if (SUCCEEDED(removed)) return;
    discardDeviceResources("device_removed_check", removed, true);
  }

  D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
  const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0,
                                      D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
  UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
  HRESULT hr = E_FAIL;
  bool usedWarp = false;
  if (!g->forceWarpRender) {
    hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, levels,
                           ARRAYSIZE(levels), D3D11_SDK_VERSION, &g->d3dDevice, &level, nullptr);
  }
  if (FAILED(hr) || !g->d3dDevice) {
    hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags, levels,
                           ARRAYSIZE(levels), D3D11_SDK_VERSION, &g->d3dDevice, &level, nullptr);
    usedWarp = SUCCEEDED(hr) && g->d3dDevice != nullptr;
    if (usedWarp) g->forceWarpRender = true;
  }
  if (!g->d3dDevice) {
    TR_LOG_ERROR("gui", "D3D11CreateDevice failed hr=0x%08lx force_warp=%d", (unsigned long)hr,
                 g->forceWarpRender ? 1 : 0);
    return;
  }
  g->usingWarpRender = usedWarp;

  hr = g->d3dDevice->QueryInterface(IID_PPV_ARGS(&g->dxgiDevice));
  if (SUCCEEDED(hr) && g->dxgiDevice) {
    IDXGIAdapter* adapter = nullptr;
    if (SUCCEEDED(g->dxgiDevice->GetAdapter(&adapter))) {
      hr = adapter->GetParent(IID_PPV_ARGS(&g->dxgiFactory));
      release(adapter);
    } else {
      hr = E_FAIL;
    }
  }
  D2D1_FACTORY_OPTIONS options{};
  if (SUCCEEDED(hr)) {
    hr = D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory1), &options,
                           reinterpret_cast<void**>(&g->d2dFactory));
  }
  if (SUCCEEDED(hr) && g->d2dFactory) {
    hr = g->d2dFactory->CreateDevice(g->dxgiDevice, &g->d2dDevice);
  }
  if (SUCCEEDED(hr) && g->d2dDevice) {
    hr = g->d2dDevice->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &g->dc);
  }
  if (SUCCEEDED(hr) && g->dc) {
    g->dc->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
    hr = g->dc->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 1), &g->brush);
  }
  if (SUCCEEDED(hr) && g->d2dFactory) {
    D2D1_STROKE_STYLE_PROPERTIES roundProps = D2D1::StrokeStyleProperties(
        D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND);
    g->d2dFactory->CreateStrokeStyle(roundProps, nullptr, 0, &g->roundStroke);

    const float dashes[] = {5.0f, 4.0f};
    D2D1_STROKE_STYLE_PROPERTIES dashProps = D2D1::StrokeStyleProperties(
        D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND,
        10.0f, D2D1_DASH_STYLE_CUSTOM, 0.0f);
    g->d2dFactory->CreateStrokeStyle(dashProps, dashes, ARRAYSIZE(dashes), &g->dashStroke);
  }
  if (SUCCEEDED(hr)) {
    hr = DCompositionCreateDevice(g->dxgiDevice, IID_PPV_ARGS(&g->dcompDevice));
    if (SUCCEEDED(hr) && g->dcompDevice) {
      hr = g->dcompDevice->CreateTargetForHwnd(g->hwnd, TRUE, &g->dcompTarget);
      if (SUCCEEDED(hr)) hr = g->dcompDevice->CreateVisual(&g->dcompVisual);
      if (SUCCEEDED(hr) && g->dcompTarget && g->dcompVisual) {
        hr = g->dcompTarget->SetRoot(g->dcompVisual);
      }
    }
  }
  if (FAILED(hr) || !g->dxgiFactory || !g->dc || !g->brush || !g->dcompDevice || !g->dcompTarget ||
      !g->dcompVisual) {
    const bool retryWarp = !usedWarp;
    discardDeviceResources("create_device_resources_failed", hr, retryWarp);
    if (retryWarp) {
      createDeviceResources();
    }
    return;
  }
  TR_LOG_INFO("gui", "graphics device ready renderer=%s feature_level=0x%x",
              usedWarp ? "warp" : "hardware", (unsigned)level);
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
  if (g->fmtCellZoom && g->fmtCellZoomCenter && g->fmtCellZoomRight &&
      std::fabs(clamped - g->cachedTableFontZoom) < 0.005f) {
    return;
  }
  release(g->fmtCellZoom);
  release(g->fmtCellZoomCenter);
  release(g->fmtCellZoomRight);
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
  makeCellFmt(DWRITE_TEXT_ALIGNMENT_TRAILING, &g->fmtCellZoomRight);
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
    HRESULT hr = g->dxgiFactory->CreateSwapChainForComposition(g->dxgiDevice, &scDesc, nullptr,
                                                               &g->swapChain);
    if (FAILED(hr)) {
      if (isDeviceLostHr(hr) || !g->usingWarpRender) {
        discardDeviceResources("create_swapchain_failed", hr, true);
      }
      return;
    }
    g->dcompVisual->SetContent(g->swapChain);
    HRESULT commitHr = g->dcompDevice->Commit();
    if (FAILED(commitHr) && isDeviceLostHr(commitHr)) {
      discardDeviceResources("dcomp_commit_failed", commitHr, true);
      return;
    }
  } else if (pxW != g->surfaceW || pxH != g->surfaceH) {
    HRESULT hr = g->swapChain->ResizeBuffers(0, pxW, pxH, DXGI_FORMAT_B8G8R8A8_UNORM, 0);
    if (FAILED(hr)) {
      if (isDeviceLostHr(hr)) {
        discardDeviceResources("resize_buffers_device_lost", hr, true);
      } else {
        release(g->swapChain);
        g->surfaceW = g->surfaceH = 0;
        g->surfaceDpi = 0.0f;
      }
      return;
    }
  }

  IDXGISurface* dxgiSurface = nullptr;
  HRESULT bufHr = g->swapChain->GetBuffer(0, IID_PPV_ARGS(&dxgiSurface));
  if (SUCCEEDED(bufHr)) {
    D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), g->dpi,
        g->dpi);
    HRESULT bmpHr = g->dc->CreateBitmapFromDxgiSurface(dxgiSurface, props, &g->backBufferBmp);
    release(dxgiSurface);
    if (FAILED(bmpHr) && isDeviceLostHr(bmpHr)) {
      discardDeviceResources("create_backbuffer_bmp_failed", bmpHr, true);
      return;
    }
  } else if (isDeviceLostHr(bufHr)) {
    discardDeviceResources("get_swapchain_buffer_failed", bufHr, true);
    return;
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
    case IconKind::PanelLeft: {
      D2D1_RECT_F box = D2D1::RectF(cx - h * 0.85f, cy - h * 0.72f, cx + h * 0.85f, cy + h * 0.72f);
      g->dc->DrawRoundedRectangle(D2D1::RoundedRect(box, 2.0f, 2.0f), g->brush, sw, st);
      float divX = cx - h * 0.25f;
      if (filled) {
        D2D1_RECT_F pane = D2D1::RectF(box.left + 1.0f, box.top + 1.0f, divX, box.bottom - 1.0f);
        g->dc->FillRoundedRectangle(D2D1::RoundedRect(pane, 1.2f, 1.2f), g->brush);
      }
      g->dc->DrawLine(D2D1::Point2F(divX, box.top + 0.5f), D2D1::Point2F(divX, box.bottom - 0.5f),
                      g->brush, sw, st);
      break;
    }
    case IconKind::Sparkles: {
      // Crisp 4-point star + tiny accent star (smart cleanup / magic wand motif).
      auto drawStar = [&](float sx, float sy, float r) {
        ID2D1PathGeometry* geo = nullptr;
        if (SUCCEEDED(g->d2dFactory->CreatePathGeometry(&geo))) {
          ID2D1GeometrySink* sink = nullptr;
          if (SUCCEEDED(geo->Open(&sink))) {
            const float c = r * 0.26f;
            sink->BeginFigure(D2D1::Point2F(sx, sy - r), D2D1_FIGURE_BEGIN_HOLLOW);
            sink->AddQuadraticBezier(D2D1::QuadraticBezierSegment(D2D1::Point2F(sx + c, sy - c),
                                                                  D2D1::Point2F(sx + r, sy)));
            sink->AddQuadraticBezier(D2D1::QuadraticBezierSegment(D2D1::Point2F(sx + c, sy + c),
                                                                  D2D1::Point2F(sx, sy + r)));
            sink->AddQuadraticBezier(D2D1::QuadraticBezierSegment(D2D1::Point2F(sx - c, sy + c),
                                                                  D2D1::Point2F(sx - r, sy)));
            sink->AddQuadraticBezier(D2D1::QuadraticBezierSegment(D2D1::Point2F(sx - c, sy - c),
                                                                  D2D1::Point2F(sx, sy - r)));
            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
            sink->Close();
            g->dc->DrawGeometry(geo, g->brush, sw * 0.95f, st);
            release(sink);
          }
          release(geo);
        }
      };
      drawStar(cx - h * 0.16f, cy + h * 0.08f, h * 0.68f);
      g->dc->DrawLine(D2D1::Point2F(cx + h * 0.52f, cy - h * 0.78f),
                      D2D1::Point2F(cx + h * 0.52f, cy - h * 0.30f), g->brush, sw * 0.9f, st);
      g->dc->DrawLine(D2D1::Point2F(cx + h * 0.28f, cy - h * 0.54f),
                      D2D1::Point2F(cx + h * 0.76f, cy - h * 0.54f), g->brush, sw * 0.9f, st);
      break;
    }
    case IconKind::Eraser: {
      // Tilted Fluent eraser block resting on a subtle baseline.
      D2D1_POINT_2F p0 = D2D1::Point2F(cx - h * 0.10f, cy - h * 0.74f);
      D2D1_POINT_2F p1 = D2D1::Point2F(cx + h * 0.78f, cy - h * 0.06f);
      D2D1_POINT_2F p2 = D2D1::Point2F(cx + h * 0.12f, cy + h * 0.74f);
      D2D1_POINT_2F p3 = D2D1::Point2F(cx - h * 0.42f, cy + h * 0.74f);
      D2D1_POINT_2F p4 = D2D1::Point2F(cx - h * 0.78f, cy + h * 0.30f);
      g->dc->DrawLine(p0, p1, g->brush, sw, st);
      g->dc->DrawLine(p1, p2, g->brush, sw, st);
      g->dc->DrawLine(p2, p3, g->brush, sw, st);
      g->dc->DrawLine(p3, p4, g->brush, sw, st);
      g->dc->DrawLine(p4, p0, g->brush, sw, st);
      g->dc->DrawLine(D2D1::Point2F(cx - h * 0.44f, cy - h * 0.22f),
                      D2D1::Point2F(cx + h * 0.40f, cy + h * 0.42f), g->brush, sw * 0.9f, st);
      g->dc->DrawLine(D2D1::Point2F(cx + h * 0.12f, cy + h * 0.74f),
                      D2D1::Point2F(cx + h * 0.84f, cy + h * 0.74f), g->brush, sw, st);
      break;
    }
    case IconKind::Crop: {
      // Classic interlocking crop L-brackets.
      const float o = h * 0.48f;
      const float ext = h * 0.84f;
      g->dc->DrawLine(D2D1::Point2F(cx - o, cy - ext), D2D1::Point2F(cx - o, cy + o), g->brush, sw, st);
      g->dc->DrawLine(D2D1::Point2F(cx - o, cy + o), D2D1::Point2F(cx + ext, cy + o), g->brush, sw, st);
      g->dc->DrawLine(D2D1::Point2F(cx - ext, cy - o), D2D1::Point2F(cx + o, cy - o), g->brush, sw, st);
      g->dc->DrawLine(D2D1::Point2F(cx + o, cy - o), D2D1::Point2F(cx + o, cy + ext), g->brush, sw, st);
      break;
    }
    case IconKind::RotateCw: {
      // Open clockwise circular arc with crisp arrowhead.
      const float r = h * 0.68f;
      const float a1 = 150.0f * kPi / 180.0f;
      const float a2 = -30.0f * kPi / 180.0f;
      ID2D1PathGeometry* geo = nullptr;
      if (SUCCEEDED(g->d2dFactory->CreatePathGeometry(&geo))) {
        ID2D1GeometrySink* sink = nullptr;
        if (SUCCEEDED(geo->Open(&sink))) {
          sink->BeginFigure(D2D1::Point2F(cx + r * std::cos(a1), cy + r * std::sin(a1)),
                            D2D1_FIGURE_BEGIN_HOLLOW);
          sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(cx + r * std::cos(a2), cy + r * std::sin(a2)),
                                        D2D1::SizeF(r, r), 0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE,
                                        D2D1_ARC_SIZE_LARGE));
          sink->EndFigure(D2D1_FIGURE_END_OPEN);
          sink->Close();
          g->dc->DrawGeometry(geo, g->brush, sw, st);
          release(sink);
        }
        release(geo);
      }
      const float ex = cx + r * std::cos(a2);
      const float ey = cy + r * std::sin(a2);
      g->dc->DrawLine(D2D1::Point2F(ex, ey), D2D1::Point2F(ex - h * 0.42f, ey - h * 0.02f),
                      g->brush, sw, st);
      g->dc->DrawLine(D2D1::Point2F(ex, ey), D2D1::Point2F(ex + h * 0.06f, ey - h * 0.44f),
                      g->brush, sw, st);
      break;
    }
    case IconKind::Undo: {
      // Curved left-pointing undo arrow.
      const float yT = cy - h * 0.28f;
      const float yB = cy + h * 0.56f;
      const float xL = cx - h * 0.72f;
      const float xR = cx + h * 0.66f;
      g->dc->DrawLine(D2D1::Point2F(xL, yT), D2D1::Point2F(cx + h * 0.22f, yT), g->brush, sw, st);
      g->dc->DrawLine(D2D1::Point2F(xL, yT), D2D1::Point2F(xL + h * 0.38f, yT - h * 0.36f),
                      g->brush, sw, st);
      g->dc->DrawLine(D2D1::Point2F(xL, yT), D2D1::Point2F(xL + h * 0.38f, yT + h * 0.36f),
                      g->brush, sw, st);
      ID2D1PathGeometry* geo = nullptr;
      if (SUCCEEDED(g->d2dFactory->CreatePathGeometry(&geo))) {
        ID2D1GeometrySink* sink = nullptr;
        if (SUCCEEDED(geo->Open(&sink))) {
          const float r = (yB - yT) * 0.5f;
          sink->BeginFigure(D2D1::Point2F(cx + h * 0.22f, yT), D2D1_FIGURE_BEGIN_HOLLOW);
          sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(cx + h * 0.22f, yB), D2D1::SizeF(r, r), 0.0f,
                                        D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
          sink->AddLine(D2D1::Point2F(cx - h * 0.32f, yB));
          sink->EndFigure(D2D1_FIGURE_END_OPEN);
          sink->Close();
          g->dc->DrawGeometry(geo, g->brush, sw, st);
          release(sink);
        }
        release(geo);
      }
      (void)xR;
      break;
    }
    case IconKind::Redo: {
      // Curved right-pointing redo arrow (mirror of Undo).
      const float yT = cy - h * 0.28f;
      const float yB = cy + h * 0.56f;
      const float xR = cx + h * 0.72f;
      g->dc->DrawLine(D2D1::Point2F(cx - h * 0.22f, yT), D2D1::Point2F(xR, yT), g->brush, sw, st);
      g->dc->DrawLine(D2D1::Point2F(xR, yT), D2D1::Point2F(xR - h * 0.38f, yT - h * 0.36f),
                      g->brush, sw, st);
      g->dc->DrawLine(D2D1::Point2F(xR, yT), D2D1::Point2F(xR - h * 0.38f, yT + h * 0.36f),
                      g->brush, sw, st);
      ID2D1PathGeometry* geo = nullptr;
      if (SUCCEEDED(g->d2dFactory->CreatePathGeometry(&geo))) {
        ID2D1GeometrySink* sink = nullptr;
        if (SUCCEEDED(geo->Open(&sink))) {
          const float r = (yB - yT) * 0.5f;
          sink->BeginFigure(D2D1::Point2F(cx - h * 0.22f, yT), D2D1_FIGURE_BEGIN_HOLLOW);
          sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(cx - h * 0.22f, yB), D2D1::SizeF(r, r), 0.0f,
                                        D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE,
                                        D2D1_ARC_SIZE_SMALL));
          sink->AddLine(D2D1::Point2F(cx + h * 0.32f, yB));
          sink->EndFigure(D2D1_FIGURE_END_OPEN);
          sink->Close();
          g->dc->DrawGeometry(geo, g->brush, sw, st);
          release(sink);
        }
        release(geo);
      }
      break;
    }
    case IconKind::Stamp: {
      // Minimal circular seal with inner ring (red-stamp removal motif).
      g->dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), h * 0.76f, h * 0.76f), g->brush, sw);
      g->dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), h * 0.36f, h * 0.36f), g->brush,
                         sw * 0.85f);
      break;
    }
    case IconKind::Compare: {
      // Split-frame before/after icon.
      D2D1_RECT_F box = D2D1::RectF(cx - h * 0.80f, cy - h * 0.66f, cx + h * 0.80f, cy + h * 0.66f);
      g->dc->DrawRoundedRectangle(D2D1::RoundedRect(box, 2.0f, 2.0f), g->brush, sw, st);
      g->dc->DrawLine(D2D1::Point2F(cx, box.top - h * 0.16f),
                      D2D1::Point2F(cx, box.bottom + h * 0.16f), g->brush, sw, st);
      D2D1_RECT_F half = D2D1::RectF(box.left + 1.5f, box.top + 1.5f, cx - 1.0f, box.bottom - 1.5f);
      D2D1_COLOR_F tint = color;
      tint.a *= 0.28f;
      setBrush(tint);
      g->dc->FillRectangle(half, g->brush);
      setBrush(color);
      break;
    }
    case IconKind::Eyedropper: {
      // Crisp 45-deg Fluent pipette / eyedropper for watermark sampling ("选水印").
      g->dc->DrawLine(D2D1::Point2F(cx - h * 0.72f, cy + h * 0.72f),
                      D2D1::Point2F(cx + h * 0.18f, cy - h * 0.18f), g->brush, sw * 1.15f, st);
      g->dc->DrawLine(D2D1::Point2F(cx - h * 0.06f, cy - h * 0.42f),
                      D2D1::Point2F(cx + h * 0.42f, cy + h * 0.06f), g->brush, sw * 1.25f, st);
      g->dc->DrawLine(D2D1::Point2F(cx + h * 0.18f, cy - h * 0.18f),
                      D2D1::Point2F(cx + h * 0.66f, cy - h * 0.66f), g->brush, sw * 1.8f, st);
      g->dc->FillEllipse(
          D2D1::Ellipse(D2D1::Point2F(cx - h * 0.76f, cy + h * 0.76f), h * 0.14f, h * 0.14f),
          g->brush);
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
    case tr::TableAlgorithm::SelfDeveloped: return L"self";
    case tr::TableAlgorithm::MinerU: return L"mineru";
    case tr::TableAlgorithm::MinerUStandard: return L"mineru-standard";
    case tr::TableAlgorithm::MinerUAdvanced: return L"mineru-advanced";
    case tr::TableAlgorithm::Auto:
    default: return L"auto";
  }
}

tr::TableAlgorithm dirToAlgorithm(const std::wstring& dir) {
  if (dir == L"self" || dir == L"native")
    return tr::TableAlgorithm::SelfDeveloped;
  if (dir == L"mineru" || dir == L"mineru-basic" || dir == L"basic")
    return tr::TableAlgorithm::MinerU;
  if (dir == L"mineru-standard" || dir == L"standard")
    return tr::TableAlgorithm::MinerUStandard;
  if (dir == L"mineru-advanced" || dir == L"advanced")
    return tr::TableAlgorithm::MinerUAdvanced;
  return tr::TableAlgorithm::Auto;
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
  if (e.sameFlags(tr::EnhanceOptions::forPreset(tr::PreprocessMode::ScanPhoto))) return 1;
  if (e.sameFlags(tr::EnhanceOptions::forPreset(tr::PreprocessMode::Interference))) return 2;
  if (e.sameFlags(tr::EnhanceOptions::forPreset(tr::PreprocessMode::DarkColor))) return 3;
  if (e.sameFlags(tr::EnhanceOptions::forPreset(tr::PreprocessMode::LowQuality))) return 4;
  return 0;
}

std::wstring selectedAlgorithm() {
  Ctrl* c = findCtrl(kCtrlComboAlgorithm);
  if (!c || !c->items || c->sel < 0 || c->sel >= c->itemCount) {
    return g ? algorithmToDir(g->tableAlgorithm) : L"auto";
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

const wchar_t* quickModeHintText(int sel) {
  switch (sel) {
    case 0: return L"智能选择：电子 PDF 直提，常规用内置引擎，疑难表自动切换 MinerU / VLM";
    case 1: return L"内置引擎（PP-OCR + 单元格检测 + 网格重建），快速稳定";
    case 2: return L"MinerU v4.4.1，常规图片与扫描件";
    case 3: return L"电子 PDF 直提，图片用本地视觉模型";
    case 4: return L"全本地视觉模型，适合复杂版式";
    case 5: return L"百度 AI Studio 识别，需云端 Token";
    case 6: return L"腾讯云表格识别 V3，需 SecretId/Key";
    default: return L"";
  }
}

void syncQuickModeFromUnderlying() {
  Ctrl* qm = findCtrl(kCtrlComboQuickMode);
  if (!qm) return;
  std::wstring target;
  if (sourceIsTencent()) {
    target = L"cloud-tencent";
  } else if (sourceIsPaddleCloud()) {
    target = L"cloud-baidu";
  } else {
    target = algorithmToDir(currentTableAlgorithm());
  }
  for (int i = 0; i < qm->itemCount; ++i) {
    if (qm->items[i].dir == target) {
      qm->sel = i;
      return;
    }
  }
  qm->sel = 0;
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
  addBtn(kCtrlSidebarToggle, L"", BtnVariant::Subtle, IconKind::PanelLeft);
  addBtn(kCtrlInfoClose, L"", BtnVariant::Subtle, IconKind::Close);
  addBtn(kCtrlInfoCopy, L"", BtnVariant::Subtle, IconKind::Copy);
  setTip(kCtrlSettings, L"设置");
  setTip(kCtrlSidebarToggle, L"收起 / 展开左侧设置栏");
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
  addCombo(kCtrlComboQuickMode, L"识别模式", g_quickModeChoices);
  addToggle(kCtrlToggleAutoEnhance, L"智能画质修复",
            L"自动检测截图倾斜、深色背景、水印或模糊并按需修复，清晰原图直接识别");
  addToggle(kCtrlToggleAutoRec, L"导入后自动识别",
            L"拖入、打开或粘贴图片后立即自动开始识别，无需再点「开始识别」");
  addBtn(kCtrlAdvancedToggle, L"高级参数  ▸", BtnVariant::Subtle, IconKind::Sliders);
  setTip(kCtrlAdvancedToggle, L"展开或收起底层模型、推理设备、云端密钥与单项图像增强选项");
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
    auto restoreComboDir = [](int ctrlId, const std::string& savedDir) {
      if (savedDir.empty()) return;
      Ctrl* c = findCtrl(ctrlId);
      if (!c) return;
      const std::wstring target = utf8ToWide(savedDir);
      for (int i = 0; i < c->itemCount; ++i) {
        if (c->items[i].dir == target) {
          c->sel = i;
          return;
        }
      }
    };
    restoreComboDir(kCtrlComboSource, g->ocrSource);
    restoreComboDir(kCtrlComboStruct, g->structureModel);
    restoreComboDir(kCtrlComboDet, g->detModel);
    restoreComboDir(kCtrlComboRec, g->recModel);
  }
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
  addToggle(kCtrlToggleAutoCopy, L"识别后自动复制",
            L"识别完成后自动复制到剪贴板，可直接 Ctrl+V 粘贴到 Excel / WPS");
  addBtn(kCtrlResetModels, L"恢复推荐方案", BtnVariant::Subtle, IconKind::Reset);
  addBtn(kCtrlRunOrCancel, L"开始识别", BtnVariant::Accent, IconKind::Play);
  addBtn(kCtrlResultRunNow, L"开始识别", BtnVariant::Accent, IconKind::Play);
  addBtn(kCtrlExportXlsx, L"导出 Excel", BtnVariant::Standard, IconKind::Export);
  addBtn(kCtrlCopyTable, L"复制表格", BtnVariant::Accent, IconKind::Copy);
  addBtn(kCtrlSendToWps, L"写入 WPS", BtnVariant::Standard, IconKind::Spreadsheet);
  setTip(kCtrlCopyTable, L"复制整张表格，可直接 Ctrl+V 粘贴到 Excel / WPS");
  setTip(kCtrlExportXlsx, L"导出表格识别结果为标准 Excel (.xlsx) 工作簿（另支持 Markdown / TSV / 纯表格 .docx）");
  setTip(kCtrlSendToWps, L"直接写入当前打开的 WPS 表格并自动调整列宽");
  addBtn(kCtrlTablePrev, L"", BtnVariant::Subtle, IconKind::ChevronLeft);
  addBtn(kCtrlTableNext, L"", BtnVariant::Subtle, IconKind::ChevronRight);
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
  addBtn(kCtrlTableUndo, L"", BtnVariant::Subtle, IconKind::Undo);
  addBtn(kCtrlTableRedo, L"", BtnVariant::Subtle, IconKind::Redo);
  addBtn(kCtrlTableReset, L"", BtnVariant::Subtle, IconKind::Reset);
  addBtn(kCtrlTableNextSuspicious, L"待核对", BtnVariant::Subtle, IconKind::None);
  setTip(kCtrlTableUndo, L"撤销上一步表格修改 (Ctrl+Z)");
  setTip(kCtrlTableRedo, L"重做表格修改 (Ctrl+Y / Ctrl+Shift+Z)");
  setTip(kCtrlTableReset, L"还原为初始识别结果");
  setTip(kCtrlTableNextSuspicious, L"跳转下一处低置信度或合计异常单元格 (F8 / Shift+F8)");

  // Interactive image cleanup & live preview controls
  addBtn(kCtrlEditToggle, L"清理", BtnVariant::Subtle, IconKind::Sparkles);
  addBtn(kCtrlLayoutToggle, L"版面", BtnVariant::Subtle, IconKind::Document);
  setTip(kCtrlLayoutToggle,
         L"打开交互式版面校对：可视化增删、拖拽调整和切换正文/标题/表格/公式/图表/插图/忽略区域后再转 Word");
  addBtn(kCtrlConvertDocx, L"整页转 Word", BtnVariant::Subtle, IconKind::Export);
  setTip(kCtrlConvertDocx,
         L"整页文档还原为 Word (.docx)：保留标题、正文段落、表格、插图与可编辑图表（与表格识别导出 Excel 相互独立）");
  addBtn(kCtrlLayoutAuto, L"自动检测", BtnVariant::Standard, IconKind::Sparkles);
  setTip(kCtrlLayoutAuto, L"对当前页运行 PP-DocLayoutV4 自动版面检测并生成可编辑区域框");
  {
    static const wchar_t* kKindLabels[kCtrlLayoutKindCount] = {
        L"正文", L"标题", L"表格", L"公式", L"图表", L"插图", L"忽略",
    };
    static const wchar_t* kKindTips[kCtrlLayoutKindCount] = {
        L"[1] 设为正文段落区域（或在空白处拖拽新建正文框）",
        L"[2] 设为标题区域（或在空白处拖拽新建标题框）",
        L"[3] 设为表格区域（强制走高精度表格识别还原为原生 Word 表格）",
        L"[4] 设为数学公式区域（还原为可编辑 Word OMML 公式）",
        L"[5] 设为统计图表区域（尝试还原为可编辑 Word 原生图表）",
        L"[6] 设为插图区域（按原高清裁切嵌入 Word）",
        L"[7] 设为忽略区域（屏蔽页眉、水印、印章或干扰杂项）",
    };
    for (int i = 0; i < kCtrlLayoutKindCount; ++i) {
      addChip(kCtrlLayoutKindBase + i, kKindLabels[i], kKindTips[i]);
    }
  }
  addBtn(kCtrlLayoutDelete, L"删除", BtnVariant::Subtle, IconKind::Close);
  setTip(kCtrlLayoutDelete, L"删除当前选中的版面框 (Delete)");
  addBtn(kCtrlLayoutUndo, L"撤销", BtnVariant::Subtle, IconKind::Undo);
  setTip(kCtrlLayoutUndo, L"撤销上一步版面框调整 (Ctrl+Z)");
  addBtn(kCtrlLayoutClear, L"清空", BtnVariant::Subtle, IconKind::Reset);
  setTip(kCtrlLayoutClear, L"清空当前页的全部自定义版面框（恢复全自动版面分析）");
  addBtn(kCtrlLayoutExport, L"按校对转 Word", BtnVariant::Accent, IconKind::Export);
  setTip(kCtrlLayoutExport, L"按当前校对好的版面框立即转换为 Word (.docx)");
  setTip(kCtrlEditToggle,
         L"打开图像清理：智能涂抹去水印/红章、强力橡皮擦、裁剪旋转并实时对比预览");
  addChip(kCtrlEditModeSmart, L"智能消除",
          L"[1] 涂抹水印或红/蓝章即可自动识别消除并保护黑字；右键涂抹可恢复原图");
  if (Ctrl* c = findCtrl(kCtrlEditModeSmart)) c->icon = IconKind::Sparkles;
  addChip(kCtrlEditModePickWm, L"选水印",
          L"[2] 点选或划过水印，读取该点 RGB 并连续去除相连水印块（保护文字和表格线）；可一键应用到全图，滑块实时调容差");
  if (Ctrl* c = findCtrl(kCtrlEditModePickWm)) c->icon = IconKind::Eyedropper;
  addChip(kCtrlEditModeErase, L"橡皮擦",
          L"[3] 直接用周围纸色涂抹擦除杂物、批注或页码；右键涂抹可恢复原图");
  if (Ctrl* c = findCtrl(kCtrlEditModeErase)) c->icon = IconKind::Eraser;
  addChip(kCtrlEditModeCrop, L"裁剪",
          L"[4] 拖拽边角调整识别区域或旋转 90°，点「应用裁剪」立即生效");
  if (Ctrl* c = findCtrl(kCtrlEditModeCrop)) c->icon = IconKind::Crop;
  addChip(kCtrlEditAutoRed, L"去红章", L"一键智能去红章（红通道还原被印章压住的黑字）");
  if (Ctrl* c = findCtrl(kCtrlEditAutoRed)) c->icon = IconKind::Stamp;
  addChip(kCtrlEditAutoWm, L"去水印", L"一键开启高召回全图去水印（保护正文和表格线，可在「选水印」下调强度）");
  if (Ctrl* c = findCtrl(kCtrlEditAutoWm)) c->icon = IconKind::Sparkles;
  addBtn(kCtrlEditRotate, L"旋转 90°", BtnVariant::Standard, IconKind::RotateCw);
  setTip(kCtrlEditRotate, L"顺时针旋转 90°");
  addBtn(kCtrlEditCropApply, L"应用裁剪", BtnVariant::Accent, IconKind::Check);
  setTip(kCtrlEditCropApply, L"应用当前裁剪与旋转结果 (Enter)");
  addBtn(kCtrlEditCropCancel, L"取消", BtnVariant::Subtle, IconKind::None);
  setTip(kCtrlEditCropCancel, L"放弃本次裁剪调整 (Esc)");
  addBtn(kCtrlEditUndo, L"撤销", BtnVariant::Subtle, IconKind::Undo);
  setTip(kCtrlEditUndo, L"撤销上一步图像清理操作 (Ctrl+Z)");
  addBtn(kCtrlEditReset, L"还原", BtnVariant::Subtle, IconKind::Reset);
  setTip(kCtrlEditReset, L"清空全部图像清理编辑，恢复原图");
  addChip(kCtrlEditPdfAll, L"全部页", L"将当前去章/去水印/旋转设置应用到所有待识别 PDF 页");
}

bool canResetActiveTable();

void syncControlStates() {
  initControls();
  auto setState = [&](int id, bool enabled, bool visible = true) {
    if (Ctrl* c = findCtrl(id)) {
      c->enabled = enabled;
      c->visible = visible;
    }
  };

  const bool anyBusy = g->busy || g->docxConverting;
  const bool hasImg = !g->imagePath.empty();
  const bool hasGrid = !g->grid.empty();
  const bool paddleCloud = sourceIsPaddleCloud();
  const bool tencent = sourceIsTencent();
  const bool cloud = paddleCloud || tencent;

  const bool fullStageEdit = hasImg && (g->editBarOpen || g->layoutBarOpen);
  setState(kCtrlOpenImage, !anyBusy && !fullStageEdit, !fullStageEdit);
  setState(kCtrlPasteImage, !anyBusy && !fullStageEdit, !fullStageEdit);
  setState(kCtrlClearImage, !anyBusy && hasImg && !fullStageEdit, hasImg && !fullStageEdit);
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
  const bool showSidebar = !g->sidebarCollapsed;
  const bool showAdv = showSidebar && g->advancedExpanded;
  const bool vlm = !tencent && algorithmUsesVlm();
  syncQuickModeFromUnderlying();
  setState(kCtrlComboQuickMode, !anyBusy, showSidebar);
  setState(kCtrlToggleAutoRec, !anyBusy, showSidebar);
  if (Ctrl* ar = findCtrl(kCtrlToggleAutoRec)) {
    ar->checked = g->autoRecognize;
  }
  setState(kCtrlAdvancedToggle, true, showSidebar);
  if (Ctrl* adv = findCtrl(kCtrlAdvancedToggle)) {
    adv->label = g->advancedExpanded ? L"收起高级参数" : L"高级参数";
    adv->checked = g->advancedExpanded;
  }
  setState(kCtrlComboAlgorithm, !anyBusy && !tencent, showAdv && !tencent);
  setState(kCtrlComboVlmDevice, !anyBusy && vlm, showAdv && vlm);
  setState(kCtrlComboOcrDevice, !anyBusy && !tencent && !vlm, showAdv && !tencent && !vlm);
  setState(kCtrlComboSource, !anyBusy, showAdv);
  setState(kCtrlComboStruct, !anyBusy && !vlm, showAdv && !tencent && !vlm);
  setState(kCtrlComboDet, !anyBusy && !cloud && !vlm, showAdv && !cloud && !vlm);
  setState(kCtrlComboRec, !anyBusy && !cloud && !vlm, showAdv && !cloud && !vlm);
  setState(kCtrlCloudTokenEdit, !anyBusy && !vlm, showAdv && paddleCloud && !vlm);
  setState(kCtrlCloudTokenSave, !anyBusy && !vlm, showAdv && paddleCloud && !vlm);
  setState(kCtrlTencentIdEdit, !anyBusy, showAdv && tencent);
  setState(kCtrlTencentKeyEdit, !anyBusy, showAdv && tencent);
  setState(kCtrlTencentSave, !anyBusy, showAdv && tencent);
  const bool multiTables = !anyBusy && !fullStageEdit && g->tables.size() > 1;
  setState(kCtrlTablePrev, multiTables, multiTables);
  setState(kCtrlTableNext, multiTables, multiTables);
  const bool autoEnhanceOn = (g->enhance.mode == tr::PreprocessMode::Auto);
  if (Ctrl* ae = findCtrl(kCtrlToggleAutoEnhance)) {
    ae->enabled = !anyBusy && !tencent;
    ae->visible = showSidebar && !tencent;
    ae->checked = autoEnhanceOn;
    ae->label = (!autoEnhanceOn && g->enhance.hasActiveModeOrFlags()) ? L"智能画质修复（手动）"
                                                                      : L"智能画质修复";
  }
  if (Ctrl* au = findCtrl(kCtrlEnhanceAuto)) {
    au->enabled = !anyBusy && !tencent;
    au->visible = showAdv && !tencent;
    au->checked = autoEnhanceOn;
    au->tooltip =
        tencent
            ? L"腾讯云模式由云端直接处理，不适用本地图像增强"
            : L"开启后自动检测图像画质并按需修复（优先原图直出，仅检测到确凿缺陷时处理）；"
              L"点击下方任意单项开关或套用模板将自动切换为手动组合";
  }
  setState(kCtrlComboPreprocessMode, !anyBusy && !tencent, showAdv && !tencent);
  if (Ctrl* pm = findCtrl(kCtrlComboPreprocessMode)) {
    pm->sel = matchEnhanceTemplateIndex(g->enhance);
  }
  for (int i = 0; i < kEnhanceItemCount; ++i) {
    if (Ctrl* chip = findCtrl(kCtrlEnhanceChipBase + i)) {
      chip->enabled = !anyBusy && !tencent;
      chip->visible = showAdv;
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
  setState(kCtrlEnhanceClear, !anyBusy && !tencent && hasAnyEnhance,
           showAdv && !tencent && hasAnyEnhance);
  setState(kCtrlToggleAutoCopy, !anyBusy, showSidebar);
  if (Ctrl* ac = findCtrl(kCtrlToggleAutoCopy)) {
    ac->checked = g->autoCopyTsv;
  }
  setState(kCtrlResetModels, !anyBusy, showAdv);
  setState(kCtrlExportXlsx, !anyBusy && hasGrid && !fullStageEdit, !anyBusy && hasGrid && !fullStageEdit);
  setState(kCtrlCopyTable, !anyBusy && hasGrid && !fullStageEdit, !anyBusy && hasGrid && !fullStageEdit);
  setState(kCtrlSendToWps, !anyBusy && hasGrid && !g->wpsWriting && !fullStageEdit,
           !anyBusy && hasGrid && !fullStageEdit);
  setState(kCtrlResultRunNow, !anyBusy && hasImg && !fullStageEdit,
           !anyBusy && hasImg && !hasGrid && !fullStageEdit);
  if (Ctrl* rn = findCtrl(kCtrlResultRunNow)) {
    rn->label = L"开始识别" + shortcutSuffix(kScStartRec);
  }
  if (Ctrl* sb = findCtrl(kCtrlSidebarToggle)) {
    sb->checked = showSidebar;
    std::wstring modeName;
    if (Ctrl* qm = findCtrl(kCtrlComboQuickMode); qm && qm->sel >= 0 && qm->sel < qm->itemCount) {
      modeName = qm->items[qm->sel].label;
    }
    const std::wstring modeSuffix = modeName.empty() ? L"" : (L"（当前：" + modeName + L"）");
    sb->tooltip = (showSidebar ? L"收起左侧设置栏" : L"展开左侧设置栏") + modeSuffix;
  }
  setState(kCtrlZoomOut, hasImg && g->previewZoomExpanded, hasImg && g->previewZoomExpanded);
  setState(kCtrlZoomFit, hasImg && g->previewZoomExpanded, hasImg && g->previewZoomExpanded);
  setState(kCtrlZoom100, hasImg, hasImg);
  setState(kCtrlZoomIn, hasImg && g->previewZoomExpanded, hasImg && g->previewZoomExpanded);
  const bool hasPdf = hasImg && g->pdfPageCount > 0;
  const bool multiPdf = hasImg && g->pdfPageCount > 1;
  setState(kCtrlPdfPrev, multiPdf && g->pdfCurrentPage > 0, multiPdf);
  setState(kCtrlPdfPageJump, multiPdf, multiPdf);
  setState(kCtrlPdfNext, multiPdf && g->pdfCurrentPage + 1 < g->pdfPageCount, multiPdf);
  if (Ctrl* pageBtn = findCtrl(kCtrlPdfPageJump); pageBtn && multiPdf) {
    pageBtn->label =
        std::to_wstring(g->pdfCurrentPage + 1) + L" / " + std::to_wstring(g->pdfPageCount);
  }
  setState(kCtrlPdfRangeEdit, !anyBusy && multiPdf, multiPdf);
  setState(kCtrlPdfRangeCurrent, !anyBusy && multiPdf, multiPdf);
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
  setState(kCtrlPdfChipTextLayer, !anyBusy && hasPdf && !tencent, hasPdf);
  if (Ctrl* tl = findCtrl(kCtrlPdfChipTextLayer)) {
    tl->checked = g->pdfOpts.textLayer;
    if (tencent) {
      tl->tooltip = L"腾讯云模式由云端直接处理，不使用本地 PDF 文本层";
    } else if (!algoSupportsTextLayer) {
      tl->tooltip =
          L"当前算法始终走渲染识别；切换为「自动选择」「内置引擎」或「MinerU2.5-Pro 标准版」时优先提取电子 PDF 文本层";
    } else {
      tl->tooltip = L"电子版 PDF 优先直接提取原生文本层；关闭则强制渲染后 OCR";
    }
  }
  setState(kCtrlPdfChipMerge, !anyBusy && multiPdf, multiPdf);
  if (Ctrl* mg = findCtrl(kCtrlPdfChipMerge)) {
    mg->checked = g->pdfOpts.mergePages;
  }
  setState(kCtrlPdfChipStripNoise, !anyBusy && multiPdf && g->pdfOpts.mergePages, multiPdf);
  if (Ctrl* sn = findCtrl(kCtrlPdfChipStripNoise)) {
    sn->checked = g->pdfOpts.stripPageNoise && g->pdfOpts.mergePages;
  }

  // Interactive image cleanup & visual layout proofreading toolbar states
  const bool showEditBar = hasImg && g->editBarOpen;
  const bool showLayoutBar = hasImg && g->layoutBarOpen;
  const bool hasEdits = g->imageCleanup.isActive();
  const bool inSmart = showEditBar && g->editTool == AppState::EditTool::SmartBrush;
  const bool inPickWm = showEditBar && g->editTool == AppState::EditTool::PickWatermark;
  const bool inCrop = showEditBar && g->editTool == AppState::EditTool::Crop;
  const int curLayoutPg = (g->pdfPageCount > 0) ? g->pdfCurrentPage : 0;
  bool curPageHasLayoutBoxes = false;
  for (const auto& lb : g->docLayoutBoxes) {
    if (lb.pageIndex == curLayoutPg) { curPageHasLayoutBoxes = true; break; }
  }
  setState(kCtrlEditToggle, !anyBusy && hasImg && !g->layoutBarOpen, hasImg && !g->layoutBarOpen);
  setState(kCtrlLayoutToggle, !anyBusy && hasImg && !g->editBarOpen, hasImg && !g->editBarOpen);
  setState(kCtrlConvertDocx, !anyBusy && hasImg && !fullStageEdit, hasImg && !fullStageEdit);
  if (Ctrl* et = findCtrl(kCtrlEditToggle)) {
    et->checked = !g->editBarOpen && hasEdits;
    et->variant = g->editBarOpen ? BtnVariant::Accent : BtnVariant::Subtle;
    et->icon = g->editBarOpen ? IconKind::Check : IconKind::Sparkles;
    et->label = g->editBarOpen ? L"完成编辑" : L"清理";
  }
  if (Ctrl* lt = findCtrl(kCtrlLayoutToggle)) {
    lt->checked = !g->layoutBarOpen && !g->docLayoutBoxes.empty();
    lt->variant = g->layoutBarOpen ? BtnVariant::Standard : BtnVariant::Subtle;
    lt->icon = g->layoutBarOpen ? IconKind::Check : IconKind::Document;
    lt->label = g->layoutBarOpen ? L"完成校对" : L"版面";
  }
  setState(kCtrlLayoutAuto, !anyBusy && !g->layoutDetecting && showLayoutBar, showLayoutBar);
  if (Ctrl* la = findCtrl(kCtrlLayoutAuto)) {
    la->label = g->layoutDetecting ? L"检测中…" : L"自动检测";
  }
  static const char* kKindKeys[kCtrlLayoutKindCount] = {
      "text", "title", "table", "formula", "chart", "image", "ignore",
  };
  const std::string activeKindShow =
      (g->selectedLayoutBox >= 0 && g->selectedLayoutBox < (int)g->docLayoutBoxes.size() &&
       g->docLayoutBoxes[(size_t)g->selectedLayoutBox].pageIndex == curLayoutPg)
          ? g->docLayoutBoxes[(size_t)g->selectedLayoutBox].kind
          : g->activeLayoutDrawKind;
  for (int i = 0; i < kCtrlLayoutKindCount; ++i) {
    setState(kCtrlLayoutKindBase + i, !anyBusy && !g->layoutDetecting && showLayoutBar, showLayoutBar);
    if (Ctrl* kc = findCtrl(kCtrlLayoutKindBase + i)) {
      kc->checked = (activeKindShow == kKindKeys[i]);
    }
  }
  const bool hasSelBox =
      showLayoutBar && g->selectedLayoutBox >= 0 &&
      g->selectedLayoutBox < (int)g->docLayoutBoxes.size() &&
      g->docLayoutBoxes[(size_t)g->selectedLayoutBox].pageIndex == curLayoutPg;
  setState(kCtrlLayoutDelete, !anyBusy && hasSelBox, showLayoutBar);
  setState(kCtrlLayoutUndo, !anyBusy && showLayoutBar && !g->layoutUndoStack.empty(), showLayoutBar);
  setState(kCtrlLayoutClear, !anyBusy && showLayoutBar && curPageHasLayoutBoxes, showLayoutBar);
  setState(kCtrlLayoutExport, !anyBusy && !g->layoutDetecting && showLayoutBar, showLayoutBar);
  setState(kCtrlEditModeSmart, !anyBusy && showEditBar, showEditBar);
  setState(kCtrlEditModePickWm, !anyBusy && showEditBar, showEditBar);
  setState(kCtrlEditModeErase, !anyBusy && showEditBar, showEditBar);
  setState(kCtrlEditModeCrop, !anyBusy && showEditBar, showEditBar);
  if (Ctrl* c = findCtrl(kCtrlEditModeSmart)) c->checked = (g->editTool == AppState::EditTool::SmartBrush);
  if (Ctrl* c = findCtrl(kCtrlEditModePickWm)) c->checked = (g->editTool == AppState::EditTool::PickWatermark);
  if (Ctrl* c = findCtrl(kCtrlEditModeErase)) c->checked = (g->editTool == AppState::EditTool::EraseBrush);
  if (Ctrl* c = findCtrl(kCtrlEditModeCrop)) c->checked = (g->editTool == AppState::EditTool::Crop);
  setState(kCtrlEditAutoRed, !anyBusy && inSmart, inSmart);
  if (Ctrl* c = findCtrl(kCtrlEditAutoRed)) c->checked = g->imageCleanup.autoRedStamp;
  setState(kCtrlEditAutoWm, !anyBusy && (inSmart || inPickWm), inSmart || inPickWm);
  if (Ctrl* c = findCtrl(kCtrlEditAutoWm)) c->checked = g->imageCleanup.autoWatermark;
  setState(kCtrlEditCropApply, !anyBusy && inCrop, inCrop);
  setState(kCtrlEditCropCancel, !anyBusy && inCrop, inCrop);
  setState(kCtrlEditUndo, !anyBusy && showEditBar && !g->editUndoStack.empty(), showEditBar);
  setState(kCtrlEditReset,
           !anyBusy && showEditBar &&
               (hasEdits || g->imageCleanup.hasScopeStrokes() || g->imageCleanup.hasProtectStrokes()),
           showEditBar);
  setState(kCtrlEditPdfAll, !anyBusy && showEditBar && multiPdf, showEditBar && multiPdf);
  if (Ctrl* c = findCtrl(kCtrlEditPdfAll)) c->checked = g->imageCleanup.applyToAllPdfPages;
  const bool showTableToolbar = !anyBusy && hasGrid && !fullStageEdit;
  setState(kCtrlTableZoomOut, showTableToolbar && g->tableZoomExpanded, showTableToolbar && g->tableZoomExpanded);
  setState(kCtrlTableZoomFit, showTableToolbar && g->tableZoomExpanded, showTableToolbar && g->tableZoomExpanded);
  setState(kCtrlTableZoom100, showTableToolbar, showTableToolbar);
  setState(kCtrlTableZoomIn, showTableToolbar && g->tableZoomExpanded, showTableToolbar && g->tableZoomExpanded);
  setState(kCtrlTableUndo, showTableToolbar && !g->tableUndoStack.empty(), showTableToolbar);
  setState(kCtrlTableRedo, showTableToolbar && !g->tableRedoStack.empty(), showTableToolbar);
  setState(kCtrlTableReset, showTableToolbar && canResetActiveTable(), showTableToolbar);
  const bool showSuspicious = showTableToolbar && g->suspiciousCellCount > 0;
  setState(kCtrlTableNextSuspicious, showSuspicious, showSuspicious);
  if (Ctrl* sc = findCtrl(kCtrlTableNextSuspicious)) {
    sc->label = L"待核对 " + std::to_wstring(g->suspiciousCellCount) + L" 格";
  }
  if (Ctrl* u = findCtrl(kCtrlTableUndo)) {
    u->tooltip = g->tableUndoStack.empty()
                     ? L"撤销上一步表格修改 (Ctrl+Z)"
                     : (L"撤销上一步表格修改 (Ctrl+Z) · 可撤销 " +
                        std::to_wstring(g->tableUndoStack.size()) + L" 步");
  }
  if (Ctrl* r = findCtrl(kCtrlTableRedo)) {
    r->tooltip = g->tableRedoStack.empty()
                     ? L"重做表格修改 (Ctrl+Y / Ctrl+Shift+Z)"
                     : (L"重做表格修改 (Ctrl+Y / Ctrl+Shift+Z) · 可重做 " +
                        std::to_wstring(g->tableRedoStack.size()) + L" 步");
  }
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
      runBtn->visible = !fullStageEdit;
      runBtn->variant = BtnVariant::Danger;
      runBtn->icon = IconKind::Stop;
      runBtn->label = cancelling ? L"正在取消…" : L"取消识别";
    } else {
      runBtn->enabled = !g->docxConverting && hasImg && !fullStageEdit;
      runBtn->visible = !g->docxConverting && hasImg && hasGrid && !fullStageEdit;
      runBtn->variant = BtnVariant::Standard;
      runBtn->icon = IconKind::Reset;
      const float btnW = runBtn->rect.right - runBtn->rect.left;
      runBtn->label = (btnW > 1.0f && btnW < 92.0f) ? L"重识" : L"重新识别";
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
  const bool showSidebar = !g->sidebarCollapsed;
  const float sidebarW = showSidebar ? 256.0f : 0.0f;

  // Title bar
  g->layout.titleBar = D2D1::RectF(0, 0, W, titleH);
  g->layout.capClose = D2D1::RectF(W - capBtnW, 0, W, titleH);
  g->layout.capMax = D2D1::RectF(W - 2 * capBtnW, 0, W - capBtnW, titleH);
  g->layout.capMin = D2D1::RectF(W - 3 * capBtnW, 0, W - 2 * capBtnW, titleH);

  // Left-anchored sidebar toggle aligned with the sidebar it controls.
  const float tbBtnW = 32.0f;
  const float tbBtnGap = 4.0f;
  const float tbTop = 7.0f;
  const float tbBot = titleH - 7.0f;
  if (Ctrl* sb = findCtrl(kCtrlSidebarToggle)) {
    sb->rect = D2D1::RectF(12.0f, tbTop, 12.0f + tbBtnW, tbBot);
  }

  // Uniform titlebar utility icon row (right-to-left before the caption divider).
  float tbRight = g->layout.capMin.left - 12.0f;
  for (int id : {kCtrlThemeToggle, kCtrlPinToggle, kCtrlSettings, kCtrlCheckUpdate, kCtrlAbout}) {
    if (Ctrl* c = findCtrl(id)) {
      c->rect = D2D1::RectF(tbRight - tbBtnW, tbTop, tbRight, tbBot);
      tbRight -= (tbBtnW + tbBtnGap);
    }
  }

  // Full-width Fluent InfoBar above all columns so all cards always stay top-aligned.
  float workTop = titleH + 10.0f;
  if (g->infoBar.visible()) {
    const float ibR = std::max(pad + 120.0f, W - pad);
    g->layout.infoBar = D2D1::RectF(pad, workTop, ibR, workTop + 40.0f);
    if (Ctrl* c = findCtrl(kCtrlInfoClose)) {
      c->rect = D2D1::RectF(ibR - 34.0f, workTop + 6.0f, ibR - 6.0f, workTop + 34.0f);
    }
    if (Ctrl* c = findCtrl(kCtrlInfoCopy)) {
      c->rect = D2D1::RectF(ibR - 64.0f, workTop + 6.0f, ibR - 36.0f, workTop + 34.0f);
    }
    workTop += 40.0f + 12.0f;
  } else {
    g->layout.infoBar = D2D1::RectF(0, 0, 0, 0);
  }

  // Column 1 (Left): Simplified Quick Controls + Collapsible Advanced Accordion
  for (Ctrl& c : g->controls) c.inSidebarScroll = false;
  g->layout.modelOptionsDividerY = 0.0f;
  g->layout.enhanceHeader = D2D1::RectF(0, 0, 0, 0);
  g->layout.quickModeHint = D2D1::RectF(0, 0, 0, 0);
  if (showSidebar) {
    g->layout.sidebar = D2D1::RectF(0, workTop, sidebarW, H);
    const float sx = pad;
    const float sw = sidebarW - 2 * pad;
    const float cardTop = workTop;
    const float innerX = sx + 12.0f;
    const float innerW = sw - 24.0f;
    float cy = cardTop + 44.0f;

    auto placeCombo = [&](int id) {
      cy += 17.0f;
      if (Ctrl* c = findCtrl(id)) {
        c->rect = D2D1::RectF(innerX, cy, innerX + innerW, cy + 31.0f);
        c->inSidebarScroll = true;
      }
      cy += 31.0f + 5.0f;
    };
    auto placeEdit = [&](int id) {
      cy += 17.0f;
      if (Ctrl* e = findCtrl(id)) {
        e->rect = D2D1::RectF(innerX, cy, innerX + innerW, cy + 31.0f);
        e->inSidebarScroll = true;
      }
      cy += 31.0f + 5.0f;
    };

    const bool paddleCloud = sourceIsPaddleCloud();
    const bool tencent = sourceIsTencent();
    const bool vlm = !tencent && algorithmUsesVlm();

    // 1. Plain-language Recognition Mode selector + 1-line hint
    placeCombo(kCtrlComboQuickMode);
    g->layout.quickModeHint = D2D1::RectF(innerX, cy - 2.0f, innerX + innerW, cy + 16.0f);
    cy += 20.0f;

    // 2. Direct everyday toggles (zero jargon)
    if (!tencent) {
      if (Ctrl* c = findCtrl(kCtrlToggleAutoEnhance)) {
        c->rect = D2D1::RectF(innerX - 4.0f, cy, innerX + innerW + 4.0f, cy + 28.0f);
        c->inSidebarScroll = true;
      }
      cy += 28.0f + 4.0f;
    }
    if (Ctrl* c = findCtrl(kCtrlToggleAutoRec)) {
      c->rect = D2D1::RectF(innerX - 4.0f, cy, innerX + innerW + 4.0f, cy + 28.0f);
      c->inSidebarScroll = true;
    }
    cy += 28.0f + 4.0f;
    if (Ctrl* c = findCtrl(kCtrlToggleAutoCopy)) {
      c->rect = D2D1::RectF(innerX - 4.0f, cy, innerX + innerW + 4.0f, cy + 28.0f);
      c->inSidebarScroll = true;
    }
    cy += 28.0f + 8.0f;

    // 3. Collapsible Advanced Parameters toggle
    if (Ctrl* c = findCtrl(kCtrlAdvancedToggle)) {
      c->rect = D2D1::RectF(innerX, cy, innerX + innerW, cy + 30.0f);
      c->inSidebarScroll = true;
    }
    cy += 30.0f + 8.0f;

    if (g->advancedExpanded) {
      placeCombo(kCtrlComboSource);
      if (!tencent) placeCombo(kCtrlComboAlgorithm);
      if (vlm) placeCombo(kCtrlComboVlmDevice);
      if (!tencent && !vlm) placeCombo(kCtrlComboOcrDevice);
      if (paddleCloud && !vlm) {
        placeEdit(kCtrlCloudTokenEdit);
        if (Ctrl* b = findCtrl(kCtrlCloudTokenSave)) {
          b->rect = D2D1::RectF(innerX, cy, innerX + innerW, cy + 30.0f);
          b->inSidebarScroll = true;
        }
        cy += 30.0f + 6.0f;
      }
      if (tencent) {
        placeEdit(kCtrlTencentIdEdit);
        placeEdit(kCtrlTencentKeyEdit);
        if (Ctrl* b = findCtrl(kCtrlTencentSave)) {
          b->rect = D2D1::RectF(innerX, cy, innerX + innerW, cy + 30.0f);
          b->inSidebarScroll = true;
        }
        cy += 30.0f + 6.0f;
      }
      if (!tencent && !vlm) placeCombo(kCtrlComboStruct);
      if (!paddleCloud && !tencent && !vlm) {
        placeCombo(kCtrlComboDet);
        placeCombo(kCtrlComboRec);
      }

      // Hairline divider + granular image-enhancement controls
      g->layout.modelOptionsDividerY = cy + 2.0f;
      cy += 7.0f;
      g->layout.enhanceHeader = D2D1::RectF(innerX, cy, innerX + innerW - 42.0f, cy + 18.0f);
      if (Ctrl* clr = findCtrl(kCtrlEnhanceClear)) {
        clr->rect = D2D1::RectF(innerX + innerW - 38.0f, cy - 1.0f, innerX + innerW + 2.0f, cy + 19.0f);
        clr->inSidebarScroll = true;
      }
      cy += 21.0f;
      if (!tencent) {
        const float autoW = 74.0f;
        const float rowGap = 6.0f;
        if (Ctrl* au = findCtrl(kCtrlEnhanceAuto)) {
          au->rect = D2D1::RectF(innerX, cy, innerX + autoW, cy + 29.0f);
          au->inSidebarScroll = true;
        }
        if (Ctrl* pm = findCtrl(kCtrlComboPreprocessMode)) {
          pm->rect = D2D1::RectF(innerX + autoW + rowGap, cy, innerX + innerW, cy + 29.0f);
          pm->inSidebarScroll = true;
        }
        cy += 29.0f + 6.0f;
      }
      const float chipGap = 6.0f;
      const float chipH = 25.0f;
      const float chipW3 = (innerW - 2.0f * chipGap) / 3.0f;
      for (int i = 0; i < kEnhanceItemCount; ++i) {
        const int row = i / 3, col = i % 3;
        if (Ctrl* c = findCtrl(kCtrlEnhanceChipBase + i)) {
          const float x0 = innerX + (float)col * (chipW3 + chipGap);
          const float y0 = cy + (float)row * (chipH + chipGap);
          c->rect = D2D1::RectF(x0, y0, x0 + chipW3, y0 + chipH);
          c->inSidebarScroll = true;
        }
      }
      const int chipRows = (kEnhanceItemCount + 2) / 3;
      cy += (float)chipRows * chipH + (float)std::max(0, chipRows - 1) * chipGap + 8.0f;

      if (Ctrl* c = findCtrl(kCtrlResetModels)) {
        c->rect = D2D1::RectF(innerX, cy, innerX + innerW, cy + 28.0f);
        c->inSidebarScroll = true;
      }
      cy += 28.0f + 8.0f;
    }

    // Full-height sidebar card aligned top & bottom with the preview and result cards.
    const float cardBottom = std::max(cardTop + 96.0f, H - pad);
    const float naturalCardBottom = cy;
    g->layout.modelCard = D2D1::RectF(sx, cardTop, sx + sw, cardBottom);
    g->layout.modelCardViewport = D2D1::RectF(
        sx + 1.0f, cardTop + 43.0f, sx + sw - 1.0f, std::max(cardTop + 43.0f, cardBottom - 2.0f));
    g->sidebarMaxScrollY = std::max(0.0f, naturalCardBottom - cardBottom);
    g->sidebarScrollY = std::clamp(g->sidebarScrollY, 0.0f, g->sidebarMaxScrollY);
    if (g->sidebarScrollY > 0.0f) {
      g->layout.quickModeHint.top -= g->sidebarScrollY;
      g->layout.quickModeHint.bottom -= g->sidebarScrollY;
      g->layout.modelOptionsDividerY -= g->sidebarScrollY;
      g->layout.enhanceHeader.top -= g->sidebarScrollY;
      g->layout.enhanceHeader.bottom -= g->sidebarScrollY;
      for (Ctrl& c : g->controls) {
        if (c.inSidebarScroll) {
          c.rect.top -= g->sidebarScrollY;
          c.rect.bottom -= g->sidebarScrollY;
        }
      }
    }
  } else {
    g->layout.sidebar = D2D1::RectF(0, 0, 0, 0);
    g->layout.modelCard = D2D1::RectF(0, 0, 0, 0);
    g->layout.modelCardViewport = D2D1::RectF(0, 0, 0, 0);
    g->sidebarScrollY = 0.0f;
    g->sidebarMaxScrollY = 0.0f;
  }

  // Columns 2 & 3 workspace (Middle: Image Preview | Right: Result DataGrid)
  const float rx = showSidebar ? (sidebarW + 4.0f) : pad;
  const float rw = std::max(320.0f, W - rx - pad);
  const float ry = workTop;

  const float botY = H - pad;
  const float splitterW = 12.0f;
  const float minMidW = 250.0f;
  const float minRightW = 280.0f;
  const float cardHdrH = 42.0f;

  // Column 2 (Middle): Document / Image Preview Card
  const bool hasImg = !g->imagePath.empty();
  const bool fullStageEdit = hasImg && (g->editBarOpen || g->layoutBarOpen);
  float previewW = fullStageEdit
                       ? rw
                       : std::clamp((rw - splitterW) * g->splitRatio, minMidW,
                                    std::max(minMidW, rw - splitterW - minRightW));
  const float midL = rx;
  const float midR = rx + previewW;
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
      pdfBarH = 32.0f;
      g->layout.previewPdfRangeLabel = D2D1::RectF(barL, barT, barL + 84.0f, barT + pdfBarH);
      const float chipY = barT + (pdfBarH - 22.0f) * 0.5f;
      if (Ctrl* c = findCtrl(kCtrlPdfChipTextLayer)) {
        c->label = L"文本层";
        c->rect = D2D1::RectF(barR - 60.0f, chipY, barR, chipY + 22.0f);
      }
    } else {
      // Always single-row compact bar (36px) so vertical preview space is never eaten by a 2-row stack.
      pdfBarH = 36.0f;
      const float midBarY = barT + pdfBarH * 0.5f;
      const bool compactPdf = (previewW < 440.0f);
      const float pdfChipGap = compactPdf ? 3.0f : 5.0f;
      const float wStrip = compactPdf ? 38.0f : 64.0f;
      const float wMerge = compactPdf ? 38.0f : 64.0f;
      const float wText = compactPdf ? 38.0f : 54.0f;
      float rxChip = barR;
      if (Ctrl* c = findCtrl(kCtrlPdfChipStripNoise)) {
        c->label = compactPdf ? L"去噪" : L"去页眉脚";
        c->rect = D2D1::RectF(rxChip - wStrip, midBarY - 11.0f, rxChip, midBarY + 11.0f);
        rxChip -= (wStrip + pdfChipGap);
      }
      if (Ctrl* c = findCtrl(kCtrlPdfChipMerge)) {
        c->label = compactPdf ? L"合并" : L"跨页合并";
        c->rect = D2D1::RectF(rxChip - wMerge, midBarY - 11.0f, rxChip, midBarY + 11.0f);
        rxChip -= (wMerge + pdfChipGap);
      }
      if (Ctrl* c = findCtrl(kCtrlPdfChipTextLayer)) {
        c->label = compactPdf ? L"文本" : L"文本层";
        c->rect = D2D1::RectF(rxChip - wText, midBarY - 11.0f, rxChip, midBarY + 11.0f);
        rxChip -= (wText + (compactPdf ? 6.0f : 10.0f));
      }
      float editL = barL;
      if (!compactPdf) {
        g->layout.previewPdfRangeLabel = D2D1::RectF(barL, barT, barL + 30.0f, barT + pdfBarH);
        editL = barL + 32.0f;
      }
      const float curBtnW = compactPdf ? 46.0f : 62.0f;
      const float curGap = compactPdf ? 4.0f : 6.0f;
      const float editW = std::clamp(rxChip - editL - curBtnW - curGap, 48.0f, 136.0f);
      if (Ctrl* c = findCtrl(kCtrlPdfRangeEdit)) {
        c->rect = D2D1::RectF(editL, midBarY - 12.0f, editL + editW, midBarY + 12.0f);
      }
      if (Ctrl* c = findCtrl(kCtrlPdfRangeCurrent)) {
        c->label = compactPdf ? L"仅此页" : L"仅当前页";
        c->rect = D2D1::RectF(editL + editW + curGap, midBarY - 11.0f,
                              editL + editW + curGap + curBtnW, midBarY + 11.0f);
      }
    }
    g->layout.previewPdfBar = D2D1::RectF(midL + 1.0f, barT, midR - 1.0f, barT + pdfBarH);
  } else {
    g->layout.previewPdfBar = D2D1::RectF(0, 0, 0, 0);
  }
  float editBarH = 0.0f;
  g->layout.previewEditModeTrack = D2D1::RectF(0, 0, 0, 0);
  g->layout.previewEditTolLabel = D2D1::RectF(0, 0, 0, 0);
  g->layout.previewEditSlider = D2D1::RectF(0, 0, 0, 0);
  g->layout.previewEditBrushBadge = D2D1::RectF(0, 0, 0, 0);
  g->layout.previewEditHint = D2D1::RectF(0, 0, 0, 0);
  g->layout.previewEditDiv1X = 0.0f;
  g->layout.previewEditDiv2X = 0.0f;
  if (hasImg && g->editBarOpen) {
    const float ebTop = ry + cardHdrH + pdfBarH;
    const float ebL = midL + 12.0f;
    const float ebR = midR - 12.0f;
    const float ebAvailW = std::max(220.0f, ebR - ebL);
    const bool singleRow = (ebAvailW >= 740.0f);
    const bool compact = (ebAvailW < 480.0f);
    editBarH = singleRow ? 46.0f : 76.0f;
    g->layout.previewEditBar = D2D1::RectF(midL + 1.0f, ebTop, midR - 1.0f, ebTop + editBarH);

    // Segmented mode track: [ SmartBrush | PickWatermark | EraseBrush | Crop ]
    const float segTrackH = 30.0f;
    const float r1MidY = singleRow ? (ebTop + editBarH * 0.5f) : (ebTop + 21.0f);
    const float r1T = r1MidY - 13.0f;
    const float r1B = r1MidY + 13.0f;
    const float segPad = 3.0f;
    const float segGap = 2.0f;
    const float wSmart = compact ? 54.0f : 78.0f;
    const float wPickWm = compact ? 50.0f : 68.0f;
    const float wErase = compact ? 50.0f : 68.0f;
    const float wCrop = compact ? 48.0f : 58.0f;
    const float trackW = segPad * 2.0f + wSmart + wPickWm + wErase + wCrop + segGap * 3.0f;
    g->layout.previewEditModeTrack =
        D2D1::RectF(ebL, r1MidY - segTrackH * 0.5f, ebL + trackW, r1MidY + segTrackH * 0.5f);
    float sx = ebL + segPad;
    const float segT = g->layout.previewEditModeTrack.top + segPad;
    const float segB = g->layout.previewEditModeTrack.bottom - segPad;
    auto placeModeSeg = [&](int id, const wchar_t* full, const wchar_t* shortLbl, float w) {
      if (Ctrl* c = findCtrl(id); c && c->visible) {
        c->label = compact ? shortLbl : full;
        c->rect = D2D1::RectF(sx, segT, sx + w, segB);
        sx += w + segGap;
      }
    };
    placeModeSeg(kCtrlEditModeSmart, L"智能消除", L"消除", wSmart);
    placeModeSeg(kCtrlEditModePickWm, L"选水印", L"选印", wPickWm);
    placeModeSeg(kCtrlEditModeErase, L"橡皮擦", L"橡皮", wErase);
    placeModeSeg(kCtrlEditModeCrop, L"裁剪", L"裁剪", wCrop);

    const float gap = 6.0f;
    const float btnWUndo = compact ? 48.0f : 58.0f;
    const float btnWReset = compact ? 48.0f : 58.0f;
    const float btnWPdfAll = compact ? 46.0f : 58.0f;

    if (singleRow) {
      // Right-anchored utility actions: [Undo] [Reset] ([PdfAll])
      float erx = ebR;
      auto placeRight = [&](int id, const wchar_t* lbl, float w) {
        if (Ctrl* c = findCtrl(id); c && c->visible) {
          c->label = lbl;
          c->rect = D2D1::RectF(erx - w, r1T, erx, r1B);
          erx -= (w + gap);
        }
      };
      if (g->pdfPageCount > 1) placeRight(kCtrlEditPdfAll, L"全部页", btnWPdfAll);
      placeRight(kCtrlEditReset, L"还原", btnWReset);
      placeRight(kCtrlEditUndo, L"撤销", btnWUndo);

      float x = g->layout.previewEditModeTrack.right + 10.0f;
      g->layout.previewEditDiv1X = x;
      x += 11.0f;

      if (g->editTool == AppState::EditTool::Crop) {
        if (Ctrl* c = findCtrl(kCtrlEditRotate)) {
          c->label = L"旋转 90°";
          c->rect = D2D1::RectF(x, r1T, x + 82.0f, r1B);
          x += 82.0f + 10.0f;
        }
        erx -= 4.0f;
        g->layout.previewEditDiv2X = erx;
        erx -= 11.0f;
        if (Ctrl* c = findCtrl(kCtrlEditCropApply)) {
          c->label = L"应用裁剪";
          c->rect = D2D1::RectF(erx - 84.0f, r1T, erx, r1B);
          erx -= (84.0f + gap);
        }
        if (Ctrl* c = findCtrl(kCtrlEditCropCancel)) {
          c->label = L"取消";
          c->rect = D2D1::RectF(erx - 48.0f, r1T, erx, r1B);
          erx -= (48.0f + gap);
        }
        if (erx - x >= 90.0f) {
          g->layout.previewEditHint = D2D1::RectF(x, r1T, erx, r1B);
        }
      } else {
        g->layout.previewEditTolLabel = D2D1::RectF(x, r1T, x + 30.0f, r1B);
        x += 34.0f;
        const float sliderW = std::clamp(ebAvailW * 0.13f, 84.0f, 128.0f);
        g->layout.previewEditSlider = D2D1::RectF(x, r1T, x + sliderW, r1B);
        x += sliderW + 6.0f;
        g->layout.previewEditBrushBadge = D2D1::RectF(x, r1MidY - 10.0f, x + 28.0f, r1MidY + 10.0f);
        x += 28.0f + 10.0f;
        if (g->editTool == AppState::EditTool::SmartBrush ||
            g->editTool == AppState::EditTool::PickWatermark) {
          g->layout.previewEditDiv2X = x;
          x += 11.0f;
          const bool longAuto = (ebAvailW >= 890.0f);
          const float autoW = longAuto ? 88.0f : 72.0f;
          if (g->editTool == AppState::EditTool::SmartBrush) {
            if (Ctrl* c = findCtrl(kCtrlEditAutoRed)) {
              c->label = longAuto ? L"一键去红章" : L"去红章";
              c->rect = D2D1::RectF(x, r1T, x + autoW, r1B);
              x += autoW + gap;
            }
          }
          if (Ctrl* c = findCtrl(kCtrlEditAutoWm)) {
            c->label = longAuto ? L"一键去水印" : L"去水印";
            c->rect = D2D1::RectF(x, r1T, x + autoW, r1B);
            x += autoW + 10.0f;
          }
        }
        if (erx - x >= 110.0f) {
          g->layout.previewEditHint = D2D1::RectF(x, r1T, erx - 4.0f, r1B);
        }
      }
    } else {
      // Compact 2-row layout for narrow widths
      float rx1 = ebR;
      auto placeR1Right = [&](int id, const wchar_t* full, const wchar_t* shortLbl, float w) {
        if (Ctrl* c = findCtrl(id); c && c->visible) {
          c->label = compact ? shortLbl : full;
          c->rect = D2D1::RectF(rx1 - w, r1T, rx1, r1B);
          rx1 -= (w + gap);
        }
      };
      if (g->pdfPageCount > 1) placeR1Right(kCtrlEditPdfAll, L"全部页", L"全页", btnWPdfAll);
      placeR1Right(kCtrlEditReset, L"还原", L"还原", btnWReset);
      placeR1Right(kCtrlEditUndo, L"撤销", L"撤销", btnWUndo);

      const float r2MidY = ebTop + 56.0f;
      const float r2T = r2MidY - 13.0f;
      const float r2B = r2MidY + 13.0f;
      if (g->editTool == AppState::EditTool::Crop) {
        float x2 = ebL;
        if (Ctrl* c = findCtrl(kCtrlEditRotate)) {
          c->label = compact ? L"90°" : L"旋转 90°";
          const float w = compact ? 54.0f : 82.0f;
          c->rect = D2D1::RectF(x2, r2T, x2 + w, r2B);
          x2 += w + gap;
        }
        float rx2 = ebR;
        if (Ctrl* c = findCtrl(kCtrlEditCropApply)) {
          c->label = compact ? L"应用" : L"应用裁剪";
          const float w = compact ? 60.0f : 84.0f;
          c->rect = D2D1::RectF(rx2 - w, r2T, rx2, r2B);
          rx2 -= (w + gap);
        }
        if (Ctrl* c = findCtrl(kCtrlEditCropCancel)) {
          c->label = L"取消";
          c->rect = D2D1::RectF(rx2 - 48.0f, r2T, rx2, r2B);
          rx2 -= (48.0f + gap);
        }
        if (rx2 - x2 >= 70.0f) {
          g->layout.previewEditHint = D2D1::RectF(x2 + 4.0f, r2T, rx2, r2B);
        }
      } else {
        float x2 = ebL;
        g->layout.previewEditTolLabel = D2D1::RectF(x2, r2T, x2 + 30.0f, r2B);
        x2 += 34.0f;
        const float sliderW = std::clamp(ebAvailW * 0.24f, 76.0f, 124.0f);
        g->layout.previewEditSlider = D2D1::RectF(x2, r2T, x2 + sliderW, r2B);
        x2 += sliderW + 6.0f;
        g->layout.previewEditBrushBadge = D2D1::RectF(x2, r2MidY - 10.0f, x2 + 28.0f, r2MidY + 10.0f);
        x2 += 28.0f + 10.0f;
        float rx2 = ebR;
        if (g->editTool == AppState::EditTool::SmartBrush ||
            g->editTool == AppState::EditTool::PickWatermark) {
          const float wAuto = compact ? 68.0f : 86.0f;
          if (Ctrl* c = findCtrl(kCtrlEditAutoWm)) {
            c->label = compact ? L"去水印" : L"一键去水印";
            c->rect = D2D1::RectF(rx2 - wAuto, r2T, rx2, r2B);
            rx2 -= (wAuto + gap);
          }
          if (g->editTool == AppState::EditTool::SmartBrush) {
            if (Ctrl* c = findCtrl(kCtrlEditAutoRed)) {
              c->label = compact ? L"去红章" : L"一键去红章";
              c->rect = D2D1::RectF(rx2 - wAuto, r2T, rx2, r2B);
              rx2 -= (wAuto + gap);
            }
          }
        }
        if (rx2 - x2 >= 80.0f) {
          g->layout.previewEditHint = D2D1::RectF(x2, r2T, rx2, r2B);
        }
      }
    }
  } else {
    g->layout.previewEditBar = D2D1::RectF(0, 0, 0, 0);
  }
  float layoutBarH = 0.0f;
  g->layout.previewLayoutHint = D2D1::RectF(0, 0, 0, 0);
  if (hasImg && g->layoutBarOpen) {
    const float lbTop = ry + cardHdrH + pdfBarH;
    const float lbL = midL + 12.0f;
    const float lbR = midR - 12.0f;
    const float lbAvailW = std::max(260.0f, lbR - lbL);
    const bool singleRow = (lbAvailW >= 780.0f);
    layoutBarH = singleRow ? 44.0f : 74.0f;
    g->layout.previewLayoutBar = D2D1::RectF(midL + 1.0f, lbTop, midR - 1.0f, lbTop + layoutBarH);

    const float r1MidY = singleRow ? (lbTop + layoutBarH * 0.5f) : (lbTop + 20.0f);
    const float r1T = r1MidY - 13.0f;
    const float r1B = r1MidY + 13.0f;
    float x = lbL;
    if (Ctrl* c = findCtrl(kCtrlLayoutAuto)) {
      const float w = 84.0f;
      c->rect = D2D1::RectF(x, r1T, x + w, r1B);
      x += w + 8.0f;
    }
    const float kindW = (lbAvailW >= 620.0f) ? 46.0f : 40.0f;
    for (int i = 0; i < kCtrlLayoutKindCount; ++i) {
      if (Ctrl* c = findCtrl(kCtrlLayoutKindBase + i)) {
        c->rect = D2D1::RectF(x, r1T, x + kindW, r1B);
        x += kindW + 4.0f;
      }
    }
    const float r2MidY = singleRow ? r1MidY : (lbTop + 54.0f);
    const float r2T = r2MidY - 13.0f;
    const float r2B = r2MidY + 13.0f;
    float rx2 = lbR;
    auto placeR = [&](int id, float w) {
      if (Ctrl* c = findCtrl(id); c && c->visible) {
        c->rect = D2D1::RectF(rx2 - w, r2T, rx2, r2B);
        rx2 -= (w + 6.0f);
      }
    };
    placeR(kCtrlLayoutClear, 52.0f);
    placeR(kCtrlLayoutUndo, 52.0f);
    placeR(kCtrlLayoutDelete, 52.0f);
    if (singleRow && rx2 - x >= 110.0f) {
      g->layout.previewLayoutHint = D2D1::RectF(x + 8.0f, r1T, rx2 - 4.0f, r1B);
    } else if (!singleRow && rx2 - lbL >= 110.0f) {
      g->layout.previewLayoutHint = D2D1::RectF(lbL, r2T, rx2 - 6.0f, r2B);
    }
  } else {
    g->layout.previewLayoutBar = D2D1::RectF(0, 0, 0, 0);
  }
  g->layout.previewCanvas = D2D1::RectF(midL + 1.0f, ry + cardHdrH + pdfBarH + editBarH + layoutBarH,
                                        midR - 1.0f, botY - 1.0f);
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
    // Loaded state: focused "Done" CTA in full-stage edit mode, or subtle Fluent actions normally.
    const float hy1 = ry + 7.0f;
    const float hy2 = ry + cardHdrH - 7.0f;
    float hx = midR - 10.0f;
    if (fullStageEdit) {
      g->layout.previewActionDividerX = 0.0f;
      if (g->editBarOpen) {
        if (Ctrl* c = findCtrl(kCtrlEditToggle)) {
          const float doneW = 92.0f;
          c->rect = D2D1::RectF(hx - doneW, hy1, hx, hy2);
        }
      } else if (g->layoutBarOpen) {
        if (Ctrl* c = findCtrl(kCtrlLayoutExport)) {
          const float expW = 114.0f;
          c->rect = D2D1::RectF(hx - expW, hy1, hx, hy2);
          hx -= (expW + 6.0f);
        }
        if (Ctrl* c = findCtrl(kCtrlLayoutToggle)) {
          const float doneW = 86.0f;
          c->rect = D2D1::RectF(hx - doneW, hy1, hx, hy2);
        }
      }
    } else {
      if (Ctrl* c = findCtrl(kCtrlClearImage)) {
        c->rect = D2D1::RectF(hx - 28.0f, hy1, hx, hy2);
        hx -= 28.0f;
      }
      g->layout.previewActionDividerX = hx - 6.0f;
      hx -= 12.0f;
      const bool fullLbl = (previewW >= 430.0f);
      const bool shortLbl = (!fullLbl && previewW >= 320.0f);
      const float actW = fullLbl ? 80.0f : (shortLbl ? 54.0f : 28.0f);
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
        hx -= (actW + 6.0f);
      }
      if (Ctrl* c = findCtrl(kCtrlEditToggle)) {
        const float editW = (previewW >= 310.0f) ? 58.0f : 28.0f;
        c->label = (previewW >= 310.0f) ? L"清理" : L"";
        c->rect = D2D1::RectF(hx - editW, hy1, hx, hy2);
        hx -= (editW + 5.0f);
      }
      if (Ctrl* c = findCtrl(kCtrlLayoutToggle)) {
        const float layW = (previewW >= 340.0f) ? 58.0f : 28.0f;
        c->label = (previewW >= 340.0f) ? L"版面" : L"";
        c->rect = D2D1::RectF(hx - layW, hy1, hx, hy2);
        hx -= (layW + 5.0f);
      }
      if (Ctrl* c = findCtrl(kCtrlConvertDocx)) {
        const float wordW = (previewW >= 380.0f) ? 72.0f : 28.0f;
        c->label = (previewW >= 380.0f) ? L"转 Word" : L"";
        c->rect = D2D1::RectF(hx - wordW, hy1, hx, hy2);
      }
    }

    // Minimalist bottom-right zoom pill (single % badge at rest, expands left on hover)
    // + optional bottom-center PDF page capsule when multi-page.
    const D2D1_RECT_F& cv = g->layout.previewCanvas;
    const float dockH = 28.0f;
    const float dockW = g->previewZoomExpanded ? 146.0f : 52.0f;
    const float dockR = cv.right - 14.0f;
    const float dockB = cv.bottom - 10.0f;
    const float dockL = std::max(cv.left + 8.0f, dockR - dockW);
    const float dockT = std::max(cv.top + 8.0f, dockB - dockH);
    if (g->pdfPageCount > 1) {
      const std::wstring pageLbl =
          std::to_wstring(g->pdfCurrentPage + 1) + L" / " + std::to_wstring(g->pdfPageCount);
      const float lblW = std::max(44.0f, textWidth(pageLbl, g->fmtBodyCenter) + 14.0f);
      const float pageDockW = 6.0f + 24.0f + 2.0f + lblW + 2.0f + 24.0f + 6.0f;
      const float dockCx = (cv.left + cv.right) * 0.5f;
      float pageDockL = dockCx - pageDockW * 0.5f;
      float pageDockT = dockT;
      if (pageDockL + pageDockW + 8.0f > dockL) {
        pageDockL = std::max(cv.left + 10.0f, dockL - pageDockW - 8.0f);
        if (pageDockL + pageDockW + 8.0f > dockL) {
          pageDockL = dockCx - pageDockW * 0.5f;
          pageDockT = dockT - dockH - 6.0f;
        }
      }
      g->layout.previewPageDock =
          D2D1::RectF(pageDockL, pageDockT, pageDockL + pageDockW, pageDockT + dockH);
      float px = pageDockL + 6.0f;
      const float py1 = pageDockT + 2.0f, py2 = pageDockT + dockH - 2.0f;
      if (Ctrl* c = findCtrl(kCtrlPdfPrev)) {
        c->rect = D2D1::RectF(px, py1, px + 24.0f, py2);
        px += 26.0f;
      }
      if (Ctrl* c = findCtrl(kCtrlPdfPageJump)) {
        c->rect = D2D1::RectF(px, py1, px + lblW, py2);
        px += lblW + 2.0f;
      }
      if (Ctrl* c = findCtrl(kCtrlPdfNext)) {
        c->rect = D2D1::RectF(px, py1, px + 24.0f, py2);
      }
    } else {
      g->layout.previewPageDock = D2D1::RectF(0, 0, 0, 0);
    }
    g->layout.previewZoomDock = D2D1::RectF(dockL, dockT, dockL + dockW, dockT + dockH);
    const float zy1 = dockT + 2.0f, zy2 = dockT + dockH - 2.0f;
    if (g->previewZoomExpanded) {
      float zx = dockL + 5.0f;
      if (Ctrl* c = findCtrl(kCtrlZoomOut)) {
        c->rect = D2D1::RectF(zx, zy1, zx + 24.0f, zy2);
        zx += 26.0f;
      }
      if (Ctrl* c = findCtrl(kCtrlZoom100)) {
        c->rect = D2D1::RectF(zx, zy1, zx + 44.0f, zy2);
        zx += 46.0f;
      }
      if (Ctrl* c = findCtrl(kCtrlZoomIn)) {
        c->rect = D2D1::RectF(zx, zy1, zx + 24.0f, zy2);
        zx += 26.0f;
      }
      if (Ctrl* c = findCtrl(kCtrlZoomFit)) {
        c->rect = D2D1::RectF(zx, zy1, zx + 38.0f, zy2);
      }
    } else {
      if (Ctrl* c = findCtrl(kCtrlZoom100)) {
        c->rect = D2D1::RectF(dockL + 3.0f, zy1, dockL + dockW - 3.0f, zy2);
      }
      for (int id : {kCtrlZoomOut, kCtrlZoomIn, kCtrlZoomFit}) {
        if (Ctrl* c = findCtrl(id)) c->rect = D2D1::RectF(0, 0, 0, 0);
      }
    }
  }

  // Vertical Splitter
  if (fullStageEdit) {
    g->layout.splitter = D2D1::RectF(0, 0, 0, 0);
    g->layout.tableCard = D2D1::RectF(0, 0, 0, 0);
    g->layout.tableHeader = D2D1::RectF(0, 0, 0, 0);
    g->layout.tableFormulaBar = D2D1::RectF(0, 0, 0, 0);
    g->layout.tableNameBox = D2D1::RectF(0, 0, 0, 0);
    g->layout.tableFormulaInput = D2D1::RectF(0, 0, 0, 0);
    g->layout.tableBody = D2D1::RectF(0, 0, 0, 0);
    g->layout.tableFooter = D2D1::RectF(0, 0, 0, 0);
    g->layout.tableZoomDock = D2D1::RectF(0, 0, 0, 0);
  } else {
    g->layout.splitter = D2D1::RectF(midR, ry, midR + splitterW, botY);

    // Column 3 (Right): Result DataGrid Card
    const float rightL = midR + splitterW;
    const float rightR = rx + rw;
    const bool showResultFooter = !g->busy && !g->grid.empty();
    const float footerH = showResultFooter ? 44.0f : 0.0f;
    const float formulaH = showResultFooter ? kGridFormulaBarH : 0.0f;
    g->layout.tableCard = D2D1::RectF(rightL, ry, rightR, botY);
    g->layout.tableHeader = D2D1::RectF(rightL, ry, rightR, ry + cardHdrH);
    if (showResultFooter) {
      const float fbTop = ry + cardHdrH;
      const float fbBot = fbTop + formulaH;
      g->layout.tableFormulaBar = D2D1::RectF(rightL + 1.0f, fbTop, rightR - 1.0f, fbBot);
      const float nameW = std::min(84.0f, std::max(56.0f, (rightR - rightL) * 0.16f));
      g->layout.tableNameBox =
          D2D1::RectF(rightL + 6.0f, fbTop + 4.0f, rightL + 6.0f + nameW, fbBot - 4.0f);
      const float fbBtnW = 26.0f;
      const float fbBtnGap = 3.0f;
      const float fbBtnTop = fbTop + 3.0f;
      const float fbBtnBot = fbBot - 3.0f;
      float fbx = rightR - 6.0f;
      if (Ctrl* c = findCtrl(kCtrlTableReset)) {
        c->rect = D2D1::RectF(fbx - fbBtnW, fbBtnTop, fbx, fbBtnBot);
        fbx -= (fbBtnW + fbBtnGap);
      }
      if (Ctrl* c = findCtrl(kCtrlTableRedo)) {
        c->rect = D2D1::RectF(fbx - fbBtnW, fbBtnTop, fbx, fbBtnBot);
        fbx -= (fbBtnW + fbBtnGap);
      }
      if (Ctrl* c = findCtrl(kCtrlTableUndo)) {
        c->rect = D2D1::RectF(fbx - fbBtnW, fbBtnTop, fbx, fbBtnBot);
        fbx -= (fbBtnW + 6.0f);
      }
      if (Ctrl* c = findCtrl(kCtrlTableNextSuspicious)) {
        if (c->visible) {
          const float sw = std::clamp(textWidth(c->label, g->fmtMicro) + 18.0f, 76.0f, 128.0f);
          c->rect = D2D1::RectF(fbx - sw, fbBtnTop, fbx, fbBtnBot);
          fbx -= (sw + 6.0f);
        } else {
          c->rect = D2D1::RectF(0, 0, 0, 0);
        }
      }
      const float inpLeft = g->layout.tableNameBox.right + 30.0f;
      g->layout.tableFormulaInput =
          D2D1::RectF(inpLeft, fbTop + 4.0f, std::max(inpLeft + 40.0f, fbx), fbBot - 4.0f);
    } else {
      g->layout.tableFormulaBar = D2D1::RectF(0, 0, 0, 0);
      g->layout.tableNameBox = D2D1::RectF(0, 0, 0, 0);
      g->layout.tableFormulaInput = D2D1::RectF(0, 0, 0, 0);
    }
    g->layout.tableBody =
        D2D1::RectF(rightL + 1.0f, ry + cardHdrH + formulaH, rightR - 1.0f, botY - 1.0f - footerH);
  if (showResultFooter) {
    g->layout.tableFooter = D2D1::RectF(rightL + 1.0f, botY - 1.0f - footerH, rightR - 1.0f, botY - 1.0f);
    const float fy1 = g->layout.tableFooter.top + 7.0f;
    const float fy2 = g->layout.tableFooter.bottom - 7.0f;
    const float availW = std::max(120.0f, (rightR - rightL) - 24.0f);
    const bool fullFooter = (availW >= 440.0f);
    const bool ultraCompact = (availW < 320.0f);
    const float fGap = ultraCompact ? 4.0f : 8.0f;
    const float copyW = fullFooter ? 104.0f : (ultraCompact ? 62.0f : 74.0f);
    const float exportW = fullFooter ? 112.0f : (ultraCompact ? 62.0f : 74.0f);
    const float wpsW = fullFooter ? 102.0f : (ultraCompact ? 60.0f : 74.0f);
    float fx = rightR - 12.0f;
    if (Ctrl* c = findCtrl(kCtrlSendToWps)) {
      c->label = fullFooter ? L"写入 WPS" : L"WPS";
      c->rect = D2D1::RectF(fx - wpsW, fy1, fx, fy2);
      fx -= (wpsW + fGap);
    }
    if (Ctrl* c = findCtrl(kCtrlExportXlsx)) {
      c->label = fullFooter ? L"导出 Excel" : L"导出";
      c->rect = D2D1::RectF(fx - exportW, fy1, fx, fy2);
      fx -= (exportW + fGap);
    }
    if (Ctrl* c = findCtrl(kCtrlCopyTable)) {
      c->label = fullFooter ? L"复制表格" : L"复制";
      c->rect = D2D1::RectF(fx - copyW, fy1, fx, fy2);
      fx -= (copyW + fGap);
    }
    if (Ctrl* c = findCtrl(kCtrlRunOrCancel)) {
      const float maxReW = std::max(56.0f, fx - (rightL + 12.0f));
      const float reW = std::min(100.0f, maxReW);
      c->label = (reW >= 92.0f) ? L"重新识别" : L"重识";
      c->rect = D2D1::RectF(rightL + 12.0f, fy1, rightL + 12.0f + reW, fy2);
    }
  } else {
    g->layout.tableFooter = D2D1::RectF(0, 0, 0, 0);
    const float bcx = (g->layout.tableBody.left + g->layout.tableBody.right) * 0.5f;
    const float bcy = (g->layout.tableBody.top + g->layout.tableBody.bottom) * 0.5f;
    if (!g->busy && hasImg) {
      if (Ctrl* rn = findCtrl(kCtrlResultRunNow)) {
        const float btnW = std::min(200.0f, std::max(130.0f, (rightR - rightL) - 64.0f));
        rn->rect = D2D1::RectF(bcx - btnW * 0.5f, bcy + 26.0f, bcx + btnW * 0.5f, bcy + 66.0f);
      }
    } else if (g->busy) {
      if (Ctrl* c = findCtrl(kCtrlRunOrCancel)) {
        c->rect = D2D1::RectF(bcx - 68.0f, bcy + 68.0f, bcx + 68.0f, bcy + 102.0f);
      }
    }
  }
  if (showResultFooter) {
    // Minimalist bottom-right zoom pill: compact single % badge at rest, expands left on hover.
    const D2D1_RECT_F& tb = g->layout.tableBody;
    const float dockH = 28.0f;
    const float dockW = g->tableZoomExpanded ? 146.0f : 52.0f;
    const float dockR = tb.right - 16.0f;
    const float dockB = tb.bottom - 16.0f;
    const float dockL = std::max(tb.left + 8.0f, dockR - dockW);
    const float dockT = std::max(tb.top + 8.0f, dockB - dockH);
    g->layout.tableZoomDock = D2D1::RectF(dockL, dockT, dockL + dockW, dockT + dockH);
    const float zy1 = dockT + 2.0f, zy2 = dockT + dockH - 2.0f;
    if (g->tableZoomExpanded) {
      float zx = dockL + 5.0f;
      if (Ctrl* c = findCtrl(kCtrlTableZoomOut)) {
        c->rect = D2D1::RectF(zx, zy1, zx + 24.0f, zy2);
        zx += 26.0f;
      }
      if (Ctrl* c = findCtrl(kCtrlTableZoom100)) {
        c->rect = D2D1::RectF(zx, zy1, zx + 44.0f, zy2);
        zx += 46.0f;
      }
      if (Ctrl* c = findCtrl(kCtrlTableZoomIn)) {
        c->rect = D2D1::RectF(zx, zy1, zx + 24.0f, zy2);
        zx += 26.0f;
      }
      if (Ctrl* c = findCtrl(kCtrlTableZoomFit)) {
        c->rect = D2D1::RectF(zx, zy1, zx + 38.0f, zy2);
      }
    } else {
      if (Ctrl* c = findCtrl(kCtrlTableZoom100)) {
        c->rect = D2D1::RectF(dockL + 3.0f, zy1, dockL + dockW - 3.0f, zy2);
      }
      for (int id : {kCtrlTableZoomOut, kCtrlTableZoomIn, kCtrlTableZoomFit}) {
        if (Ctrl* c = findCtrl(id)) c->rect = D2D1::RectF(0, 0, 0, 0);
      }
    }
  } else {
    g->layout.tableZoomDock = D2D1::RectF(0, 0, 0, 0);
  }
  if (g->tables.size() > 1) {
    float tx = rightR - 10.0f;
    std::wstring tblLbl = L"表 " + std::to_wstring(g->activeTable + 1) + L"/" +
                          std::to_wstring(g->tables.size());
    const float lblW = std::max(44.0f, textWidth(tblLbl, g->fmtMicro) + 12.0f);
    const float bw = 24.0f;
    const float midY = ry + cardHdrH * 0.5f;
    if (Ctrl* next = findCtrl(kCtrlTableNext)) {
      next->rect = D2D1::RectF(tx - bw, midY - 12.0f, tx, midY + 12.0f);
    }
    if (Ctrl* prev = findCtrl(kCtrlTablePrev)) {
      const float prevR = tx - bw - lblW;
      prev->rect = D2D1::RectF(prevR - bw, midY - 12.0f, prevR, midY + 12.0f);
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

  // One-click offline portable builder dialog (unified Fluent card-modal proportions).
  {
    const bool isConfig = (g->offlinePhase == OfflineDialogPhase::Config);
    const float dlgW = isConfig ? std::min(620.0f, W - 40.0f) : std::min(528.0f, W - 40.0f);
    const float dlgH = isConfig ? std::min(620.0f, H - 40.0f) : 300.0f;
    const float footerH = 58.0f;
    const float headerH = 52.0f;
    const float dcx = W * 0.5f, dcy = H * 0.5f;
    D2D1_RECT_F& d = g->offlineDialogRect;
    d = D2D1::RectF(dcx - dlgW * 0.5f, dcy - dlgH * 0.5f, dcx + dlgW * 0.5f, dcy + dlgH * 0.5f);
    g->offlineDialogCloseBtn =
        D2D1::RectF(d.right - 40.0f, d.top + 12.0f, d.right - 12.0f, d.top + 40.0f);

    const float padL = d.left + 22.0f;
    const float padR = d.right - 22.0f;

    // Quick-select preset buttons row (below infoCard: headerH + 12 .. +54).
    const float quickTop = d.top + headerH + 64.0f;
    const float quickH = 28.0f;
    const float quickGap = 6.0f;
    const float quickAvailW = std::max(1.0f, padR - padL - quickGap * (kOffQuickCount - 1));
    const float quickW = quickAvailW / static_cast<float>(kOffQuickCount);
    for (int i = 0; i < kOffQuickCount; ++i) {
      const float x0 = padL + static_cast<float>(i) * (quickW + quickGap);
      g->offlineQuickRects[i] = D2D1::RectF(x0, quickTop, x0 + quickW, quickTop + quickH);
    }

    // Bottom section above footer: format card (48px) + summary bar (26px).
    const float fmtCardBot = d.bottom - footerH - 10.0f;
    const float fmtCardTop = fmtCardBot - 48.0f;
    const float fmtTrackR = padR - 14.0f;
    const float fmtTrackW = 236.0f;
    const float fmtTrackL = fmtTrackR - fmtTrackW;
    const float fmtMidY = (fmtCardTop + fmtCardBot) * 0.5f;
    const float fmtSegW = (fmtTrackW - 6.0f) * 0.5f;
    for (int k = 0; k < 2; ++k) {
      const float x0 = fmtTrackL + 3.0f + static_cast<float>(k) * fmtSegW;
      g->offlineFormatSegRects[k] = D2D1::RectF(x0, fmtMidY - 13.0f, x0 + fmtSegW, fmtMidY + 13.0f);
    }

    // Scrollable model checklist viewport between quick row and summary bar.
    const float vpTop = quickTop + quickH + 10.0f;
    const float vpBot = std::max(vpTop + 60.0f, fmtCardTop - 34.0f);
    g->offlineModelViewport = D2D1::RectF(padL, vpTop, padR, vpBot);

    g->offlineModelRowRects.assign(g->offlineModelItems.size(), D2D1::RectF(0, 0, 0, 0));
    for (int grp = 0; grp < kOffGroupCount; ++grp) {
      g->offlineGroupHeaderRects[grp] = D2D1::RectF(0, 0, 0, 0);
    }
    const float rowR = padR - 8.0f;
    const float rowH = 34.0f;
    const float rowGap = 4.0f;
    const float grpH = 22.0f;
    float my = vpTop + 2.0f;
    for (int grp = 0; grp < kOffGroupCount; ++grp) {
      bool anyInGroup = false;
      for (const auto& item : g->offlineModelItems) {
        if (static_cast<int>(item.group) == grp) {
          anyInGroup = true;
          break;
        }
      }
      if (!anyInGroup) continue;
      if (my > vpTop + 4.0f) my += 6.0f;
      g->offlineGroupHeaderRects[grp] = D2D1::RectF(padL, my, rowR, my + grpH);
      my += grpH + 3.0f;
      for (size_t i = 0; i < g->offlineModelItems.size(); ++i) {
        if (static_cast<int>(g->offlineModelItems[i].group) != grp) continue;
        g->offlineModelRowRects[i] = D2D1::RectF(padL, my, rowR, my + rowH);
        my += rowH + rowGap;
      }
    }
    const float totalListH = std::max(0.0f, (my - rowGap) - vpTop);
    const float vpH = std::max(1.0f, vpBot - vpTop);
    g->offlineModelMaxScrollY = std::max(0.0f, totalListH - vpH + 4.0f);
    g->offlineModelScrollY = std::clamp(g->offlineModelScrollY, 0.0f, g->offlineModelMaxScrollY);
    if (g->offlineModelScrollY > 0.0f) {
      for (int grp = 0; grp < kOffGroupCount; ++grp) {
        if (g->offlineGroupHeaderRects[grp].bottom > g->offlineGroupHeaderRects[grp].top) {
          g->offlineGroupHeaderRects[grp].top -= g->offlineModelScrollY;
          g->offlineGroupHeaderRects[grp].bottom -= g->offlineModelScrollY;
        }
      }
      for (auto& r : g->offlineModelRowRects) {
        r.top -= g->offlineModelScrollY;
        r.bottom -= g->offlineModelScrollY;
      }
    }

    const float bH = 34.0f, bGap = 10.0f, bPadR = 22.0f;
    const float footerMidY = d.bottom - footerH * 0.5f;
    const float btnTop = footerMidY - bH * 0.5f;
    const float btnBottom = footerMidY + bH * 0.5f;
    const float btnRight = d.right - bPadR;
    float priW = 148.0f;
    float secW = 88.0f;
    bool hasSec = true;
    switch (g->offlinePhase) {
      case OfflineDialogPhase::Config:
        priW = 152.0f;
        secW = 84.0f;
        break;
      case OfflineDialogPhase::Running:
        priW = 112.0f;
        hasSec = false;
        break;
      case OfflineDialogPhase::Done:
        priW = 132.0f;
        secW = 84.0f;
        break;
      case OfflineDialogPhase::Error:
        priW = 112.0f;
        secW = 84.0f;
        break;
    }
    g->offlineDialogPrimaryBtn = D2D1::RectF(btnRight - priW, btnTop, btnRight, btnBottom);
    if (hasSec) {
      g->offlineDialogSecondaryBtn =
          D2D1::RectF(btnRight - priW - bGap - secW, btnTop, btnRight - priW - bGap, btnBottom);
    } else {
      g->offlineDialogSecondaryBtn = D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
    }
  }

  // Settings dialog: WinUI 3 two-pane Fluent layout (left nav rail + right content pane).
  {
    const float setW = std::min(744.0f, W - 40.0f);
    const float setH = std::min(608.0f, H - 40.0f);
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
    g->settingsXlsxSumsRect = D2D1::RectF(contentL, T + 446.0f, contentR, T + 502.0f);

    // Tab 1: 图像增强 (scrollable 4-group list of 14 granular toggle cards)
    {
      const float vpTop = T + 68.0f;
      const float vpBot = footerTop - 10.0f;
      g->settingsEnhanceViewport = D2D1::RectF(contentL - 2.0f, vpTop, contentR + 10.0f, vpBot);
      const float cardR = contentR - 8.0f;  // leave room for slim scrollbar
      const float cardH = 54.0f;
      const float cardGap = 6.0f;
      float ey = vpTop + 2.0f;
      for (int grp = 0; grp < kEnhanceGroupCount; ++grp) {
        if (grp > 0) ey += 8.0f;
        g->settingsEnhanceGroupRects[grp] = D2D1::RectF(contentL, ey, cardR, ey + 18.0f);
        ey += 22.0f;
        for (int i = 0; i < kEnhanceItemCount; ++i) {
          if (kEnhanceItems[i].group != grp) continue;
          g->settingsEnhanceRects[i] = D2D1::RectF(contentL, ey, cardR, ey + cardH);
          ey += cardH + cardGap;
        }
      }
      ey += 8.0f;
      g->settingsWatermarkFilterRect = D2D1::RectF(contentL, ey, cardR, ey + cardH);
      ey += cardH + cardGap;
      const float totalH = (ey - cardGap) - vpTop;
      const float vpH = std::max(1.0f, vpBot - vpTop);
      g->settingsEnhanceMaxScrollY = std::max(0.0f, totalH - vpH + 4.0f);
      g->settingsEnhanceScrollY =
          std::clamp(g->settingsEnhanceScrollY, 0.0f, g->settingsEnhanceMaxScrollY);
      if (g->settingsEnhanceScrollY > 0.0f) {
        for (int grp = 0; grp < kEnhanceGroupCount; ++grp) {
          g->settingsEnhanceGroupRects[grp].top -= g->settingsEnhanceScrollY;
          g->settingsEnhanceGroupRects[grp].bottom -= g->settingsEnhanceScrollY;
        }
        for (int i = 0; i < kEnhanceItemCount; ++i) {
          g->settingsEnhanceRects[i].top -= g->settingsEnhanceScrollY;
          g->settingsEnhanceRects[i].bottom -= g->settingsEnhanceScrollY;
        }
        g->settingsWatermarkFilterRect.top -= g->settingsEnhanceScrollY;
        g->settingsWatermarkFilterRect.bottom -= g->settingsEnhanceScrollY;
      }
    }

    // Tab 2: PDF 文档 (laid out below after layoutSegCard helper)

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

    // Tab 4: 常规 (scrollable segmented cards + update toggles + offline export)
    auto layoutSegCard = [&](D2D1_RECT_F& card, D2D1_RECT_F* segs, int count, float leftX,
                             float rightX, float top, float totalW, float cardH = 54.0f) {
      card = D2D1::RectF(leftX, top, rightX, top + cardH);
      const float trackR = card.right - 14.0f;
      const float trackL = trackR - totalW;
      const float midY = (card.top + card.bottom) * 0.5f;
      const float segTop = midY - 15.0f;
      const float segBot = midY + 15.0f;
      const float segW = (totalW - 6.0f) / (float)count;
      for (int k = 0; k < count; ++k) {
        float x0 = trackL + 3.0f + (float)k * segW;
        segs[k] = D2D1::RectF(x0, segTop + 2.0f, x0 + segW, segBot - 2.0f);
      }
    };
    {
      const float vpTop = T + 64.0f;
      const float vpBot = footerTop - 8.0f;
      g->settingsPdfViewport = D2D1::RectF(contentL - 2.0f, vpTop, contentR + 10.0f, vpBot);
      const float cardR = contentR - 8.0f;
      float py = vpTop + 2.0f;
      g->settingsPdfSecRects[0] = D2D1::RectF(contentL, py, cardR, py + 18.0f);
      py += 22.0f;
      g->settingsPdfTextLayerRect = D2D1::RectF(contentL, py, cardR, py + 54.0f);
      py += 60.0f;
      g->settingsPdfMergeRect = D2D1::RectF(contentL, py, cardR, py + 54.0f);
      py += 60.0f;
      g->settingsPdfStripNoiseRect = D2D1::RectF(contentL, py, cardR, py + 54.0f);
      py += 64.0f;

      g->settingsPdfSecRects[1] = D2D1::RectF(contentL, py, cardR, py + 18.0f);
      py += 22.0f;
      layoutSegCard(g->settingsPdfDpiCardRect, g->settingsPdfDpiSegRects, 5, contentL, cardR, py,
                    276.0f, 60.0f);
      py += 66.0f;
      layoutSegCard(g->settingsPdfMaxEdgeCardRect, g->settingsPdfMaxEdgeSegRects, 5, contentL,
                    cardR, py, 276.0f, 60.0f);
      py += 66.0f;
      layoutSegCard(g->settingsPdfTilingCardRect, g->settingsPdfTilingSegRects, 3, contentL, cardR,
                    py, 198.0f, 58.0f);
      py += 64.0f;
      g->settingsPdfRoiSupersampleRect = D2D1::RectF(contentL, py, cardR, py + 56.0f);
      py += 56.0f;

      const float totalH = py - vpTop;
      const float vpH = std::max(1.0f, vpBot - vpTop);
      g->settingsPdfMaxScrollY = std::max(0.0f, totalH - vpH + 4.0f);
      g->settingsPdfScrollY = std::clamp(g->settingsPdfScrollY, 0.0f, g->settingsPdfMaxScrollY);
      const float sy = g->settingsPdfScrollY;
      if (sy > 0.0f) {
        auto shiftR = [sy](D2D1_RECT_F& r) {
          r.top -= sy;
          r.bottom -= sy;
        };
        for (int s = 0; s < 2; ++s) shiftR(g->settingsPdfSecRects[s]);
        shiftR(g->settingsPdfTextLayerRect);
        shiftR(g->settingsPdfMergeRect);
        shiftR(g->settingsPdfStripNoiseRect);
        shiftR(g->settingsPdfDpiCardRect);
        for (int k = 0; k < 5; ++k) shiftR(g->settingsPdfDpiSegRects[k]);
        shiftR(g->settingsPdfMaxEdgeCardRect);
        for (int k = 0; k < 5; ++k) shiftR(g->settingsPdfMaxEdgeSegRects[k]);
        shiftR(g->settingsPdfTilingCardRect);
        for (int k = 0; k < 3; ++k) shiftR(g->settingsPdfTilingSegRects[k]);
        shiftR(g->settingsPdfRoiSupersampleRect);
      }
    }

    {
      const float vpTop = T + 64.0f;
      const float vpBot = footerTop - 8.0f;
      g->settingsGeneralViewport = D2D1::RectF(contentL - 2.0f, vpTop, contentR + 10.0f, vpBot);
      const float cardR = contentR - 8.0f;
      float gy = vpTop + 2.0f;
      g->settingsGeneralSecRects[0] = D2D1::RectF(contentL, gy, cardR, gy + 18.0f);
      gy += 22.0f;
      layoutSegCard(g->settingsCloseCardRect, g->settingsCloseSegRects, 3, contentL, cardR, gy,
                    246.0f, 52.0f);
      gy += 58.0f;
      layoutSegCard(g->settingsThemeCardRect, g->settingsThemeSegRects, 3, contentL, cardR, gy,
                    216.0f, 52.0f);
      gy += 58.0f;
      layoutSegCard(g->settingsPreviewWheelCardRect, g->settingsPreviewWheelSegRects, 2, contentL,
                    cardR, gy, 168.0f, 52.0f);
      gy += 64.0f;

      g->settingsGeneralSecRects[1] = D2D1::RectF(contentL, gy, cardR, gy + 18.0f);
      gy += 22.0f;
      layoutSegCard(g->settingsCacheCardRect, g->settingsCacheSegRects, 3, contentL, cardR, gy,
                    228.0f, 52.0f);
      gy += 58.0f;
      g->settingsAutoUpdateRect = D2D1::RectF(contentL, gy, cardR, gy + 50.0f);
      gy += 56.0f;
      g->settingsNotifyBgRect = D2D1::RectF(contentL, gy, cardR, gy + 50.0f);
      gy += 62.0f;

      g->settingsGeneralSecRects[2] = D2D1::RectF(contentL, gy, cardR, gy + 18.0f);
      gy += 22.0f;
      g->settingsOfflineCardRect = D2D1::RectF(contentL, gy, cardR, gy + 54.0f);
      gy += 54.0f;

      const float totalH = gy - vpTop;
      const float vpH = std::max(1.0f, vpBot - vpTop);
      g->settingsGeneralMaxScrollY = std::max(0.0f, totalH - vpH + 4.0f);
      g->settingsGeneralScrollY =
          std::clamp(g->settingsGeneralScrollY, 0.0f, g->settingsGeneralMaxScrollY);
      const float sy = g->settingsGeneralScrollY;
      if (sy > 0.0f) {
        auto shiftR = [sy](D2D1_RECT_F& r) {
          r.top -= sy;
          r.bottom -= sy;
        };
        for (int s = 0; s < 3; ++s) shiftR(g->settingsGeneralSecRects[s]);
        shiftR(g->settingsCloseCardRect);
        for (int k = 0; k < 3; ++k) shiftR(g->settingsCloseSegRects[k]);
        shiftR(g->settingsThemeCardRect);
        for (int k = 0; k < 3; ++k) shiftR(g->settingsThemeSegRects[k]);
        shiftR(g->settingsPreviewWheelCardRect);
        for (int k = 0; k < 2; ++k) shiftR(g->settingsPreviewWheelSegRects[k]);
        shiftR(g->settingsCacheCardRect);
        for (int k = 0; k < 3; ++k) shiftR(g->settingsCacheSegRects[k]);
        shiftR(g->settingsAutoUpdateRect);
        shiftR(g->settingsNotifyBgRect);
        shiftR(g->settingsOfflineCardRect);
      }
      const float offMidY =
          (g->settingsOfflineCardRect.top + g->settingsOfflineCardRect.bottom) * 0.5f;
      g->settingsOfflineBtnRect =
          D2D1::RectF(cardR - 122.0f, offMidY - 16.0f, cardR - 14.0f, offMidY + 16.0f);
    }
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
  if (g->offlineRunning) {
    g->offlineSpinPhase = std::fmod(g->offlineSpinPhase + 6.5f, 360.0f);
    keepRunning = true;
    if (g->offlineProgressPct >= 0) {
      float oDiff = (float)g->offlineProgressPct - g->animOfflineProgressPct;
      if (std::fabs(oDiff) > 0.25f) {
        g->animOfflineProgressPct += oDiff * 0.22f;
      } else {
        g->animOfflineProgressPct = (float)g->offlineProgressPct;
      }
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
  if (text.empty()) return false;
  // OUT-01: retry transiently locked Windows clipboard (other clipboard managers/apps).
  bool opened = false;
  for (int attempt = 0; attempt < 8; ++attempt) {
    if (OpenClipboard(g->hwnd)) {
      opened = true;
      break;
    }
    Sleep(15);
  }
  if (!opened) return false;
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

void commitCellEdit(bool pushUndo = true);

bool copyTableAsTsv() {
  if (g->cellEditing) commitCellEdit();
  if (g->grid.empty()) return false;
  size_t maxCols = 0;
  for (const auto& r : g->grid) maxCols = std::max(maxCols, r.size());
  std::vector<double> colPxD(g->rawColPx.begin(), g->rawColPx.end());
  std::vector<double> rowPxD(g->rawRowPx.begin(), g->rawRowPx.end());
  const bool visualStyle = g->xlsxVisualStyle;
  const tr::SheetLayout layout =
      tr::SheetLayout::autoFit(g->grid, &g->spans, visualStyle, &colPxD, &rowPxD);
  std::vector<int> colPx(maxCols, 64);
  for (size_t c = 0; c < maxCols && c < layout.colWidth.size(); ++c) {
    colPx[c] = (int)std::lround(layout.colWidth[c] * 7.0 + 5.0);
  }

  std::wstring out;
  std::string body = "<table>";
  if (maxCols > 0) {
    body += "<colgroup>";
    for (size_t c = 0; c < maxCols; ++c) {
      double pt = colPx[c] * 0.75;
      body += "<col width=\"" + std::to_string(colPx[c]) +
              "\" style=\"mso-width-source:userset;width:" + tr::xlsx_detail::fmtMetric(pt) +
              "pt\">";
    }
    body += "</colgroup>";
  }
  auto spanAt = [&](size_t r, size_t c) {
    if (r >= g->spans.size() || c >= g->spans[r].size()) return tr::CellSpan{};
    return g->spans[r][c];
  };
  for (size_t r = 0; r < g->grid.size(); ++r) {
    double rowPt = (r < layout.rowHeight.size()) ? layout.rowHeight[r] : 22.0;
    int rowPx = (int)std::lround(rowPt / 0.75);
    body += "<tr height=\"" + std::to_string(rowPx) +
            "\" style=\"mso-height-source:userset;height:" + tr::xlsx_detail::fmtMetric(rowPt) +
            "pt\">";
    for (size_t c = 0; c < maxCols; ++c) {
      const std::string& rawCell = (c < g->grid[r].size()) ? g->grid[r][c] : std::string();
      // TSV cannot carry a line break inside a field, so it becomes a space; the
      // HTML fragment keeps the break as <br> for Excel / WPS to render.
      std::string tsvCell;
      std::string htmlCell;
      for (char ch : rawCell) {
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
      int cEnd = std::min((int)maxCols, (int)c + std::max(1, span.colspan));
      int cellPx = 0;
      for (int cc = (int)c; cc < cEnd; ++cc) cellPx += colPx[(size_t)cc];
      std::string attrs;
      if (span.colspan > 1) attrs += " colspan=\"" + std::to_string(span.colspan) + "\"";
      if (span.rowspan > 1) attrs += " rowspan=\"" + std::to_string(span.rowspan) + "\"";
      attrs += " width=\"" + std::to_string(cellPx) + "\"";
      std::string style = "width:" + tr::xlsx_detail::fmtMetric(cellPx * 0.75) + "pt;";
      if (visualStyle && r == 0) {
        style += "font-weight:bold;background:#EDF2F7;text-align:center;";
      }
      attrs += " style=\"" + style + "\"";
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
      "<html xmlns:x=\"urn:schemas-microsoft-com:office:excel\">"
      "<head><meta http-equiv=\"Content-Type\" content=\"text/html; charset=utf-8\">"
      "<style>table{border-collapse:collapse;}"
      "td{border:.5pt solid windowtext;vertical-align:middle;"
      "white-space:normal;word-wrap:break-word;mso-number-format:\"\\@\";}"
      "br{mso-data-placement:same-cell;}</style></head>"
      "<body><!--StartFragment-->";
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
  setInfoBar(InfoSeverity::Success, L"已复制整张表格（含边框与合并格式），可直接粘贴到 Excel / WPS。");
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
                    const tr::SheetLayout& layout, bool visualStyle,
                    std::wstring& error, long& wpsHwnd) {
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

  const bool hasLayout = layout.colWidth.size() >= cols && layout.rowHeight.size() >= rows;
  const tr::SheetLayout computedLayout =
      hasLayout ? tr::SheetLayout{} : tr::SheetLayout::autoFit(grid, &spans, false);
  const tr::SheetLayout& effLayout = hasLayout ? layout : computedLayout;

  _variant_t start = wpsGet(sheet.pdispVal, L"Cells",
                            {_variant_t(row), _variant_t(col)});
  _variant_t end = wpsGet(sheet.pdispVal, L"Cells",
                          {_variant_t(row + (long)rows - 1),
                           _variant_t(col + (long)cols - 1)});
  _variant_t range = wpsGet(sheet.pdispVal, L"Range", {start, end});
  bool ok = range.pdispVal != nullptr;
  if (ok) {
    ok = wpsPut(range.pdispVal, L"NumberFormat", _variant_t(L"@"));
    ok = wpsPut(range.pdispVal, L"WrapText", _variant_t(true)) && ok;
    wpsPut(range.pdispVal, L"VerticalAlignment", _variant_t((long)-4108));  // xlVAlignCenter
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

  // Apply thin black borders across the whole table (including empty & merged cells).
  if (range.pdispVal) {
    _variant_t borders = wpsGet(range.pdispVal, L"Borders");
    if (borders.pdispVal) {
      wpsPut(borders.pdispVal, L"LineStyle", _variant_t((long)1));  // xlContinuous
      wpsPut(borders.pdispVal, L"Weight", _variant_t((long)2));     // xlThin
      wpsPut(borders.pdispVal, L"Color", _variant_t((long)0));      // RGB(0, 0, 0)
    }
  }
  if (visualStyle && rows > 0) {
    _variant_t hEnd = wpsGet(sheet.pdispVal, L"Cells",
                             {_variant_t(row), _variant_t(col + (long)cols - 1)});
    _variant_t hdr = wpsGet(sheet.pdispVal, L"Range", {start, hEnd});
    if (hdr.pdispVal) {
      _variant_t font = wpsGet(hdr.pdispVal, L"Font");
      if (font.pdispVal) wpsPut(font.pdispVal, L"Bold", _variant_t(true));
      _variant_t interior = wpsGet(hdr.pdispVal, L"Interior");
      if (interior.pdispVal)
        wpsPut(interior.pdispVal, L"Color", _variant_t((long)RGB(237, 242, 247)));
      wpsPut(hdr.pdispVal, L"HorizontalAlignment", _variant_t((long)-4108));  // xlHAlignCenter
    }
  }
  for (size_t c = 0; c < cols; ++c) {
    _variant_t column = wpsGet(sheet.pdispVal, L"Columns",
                               {_variant_t(col + (long)c)});
    if (!column.pdispVal) {
      ok = false;
      continue;
    }
    double w = std::clamp(effLayout.colWidth[c], 6.0, 60.0);
    ok = wpsPut(column.pdispVal, L"ColumnWidth", _variant_t(w)) && ok;
  }

  // Let WPS auto-fit rows to its active font first, then guarantee at least the
  // computed wrapped height (WPS AutoFit ignores merged cells).
  if (range.pdispVal) {
    _variant_t entireRow = wpsGet(range.pdispVal, L"EntireRow");
    if (entireRow.pdispVal) wpsCall(entireRow.pdispVal, L"AutoFit");
  }
  for (size_t r = 0; r < rows; ++r) {
    _variant_t rowObj = wpsGet(sheet.pdispVal, L"Rows", {_variant_t(row + (long)r)});
    if (!rowObj.pdispVal) continue;
    _variant_t curVar = wpsGet(rowObj.pdispVal, L"RowHeight");
    double curH = (curVar.vt == VT_R8 || curVar.vt == VT_R4 || curVar.vt == VT_I4)
                      ? (double)curVar
                      : 0.0;
    double targetH = std::clamp(std::max(curH, effLayout.rowHeight[r]), 15.0, 409.0);
    if (curH <= 0.0 || std::abs(targetH - curH) > 0.5)
      wpsPut(rowObj.pdispVal, L"RowHeight", _variant_t(targetH));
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
  if (g->cellEditing) commitCellEdit();
  if (g->wpsWriting) return;
  if (g->grid.empty()) {
    setInfoBar(InfoSeverity::Warning, L"没有可写入的表格内容。");
    return;
  }
  // OUT-01: interactive WPS write confirms target range before overwriting active sheet cells.
  if (!returnToTray && g->hwnd && IsWindowVisible(g->hwnd)) {
    const int nRows = (int)g->grid.size();
    const int nCols = tr::table_edit::gridCols(g->grid);
    const std::wstring prompt =
        L"即将把当前表格（" + std::to_wstring(nRows) + L" 行 × " + std::to_wstring(nCols) +
        L" 列）写入 WPS 表格当前活动工作表的当前选中单元格区域，可能覆盖原有单元格内容。\n\n"
        L"若不确定活动工作簿或选区，请先点「取消」或改用「导出 Excel (.xlsx)」。是否继续写入？";
    if (MessageBoxW(g->hwnd, prompt.c_str(), L"确认写入 WPS 表格",
                    MB_OKCANCEL | MB_ICONQUESTION) != IDOK) {
      return;
    }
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
  const bool visualStyle = g->xlsxVisualStyle;
  std::vector<double> colPxD(g->rawColPx.begin(), g->rawColPx.end());
  std::vector<double> rowPxD(g->rawRowPx.begin(), g->rawRowPx.end());
  auto layout = tr::SheetLayout::autoFit(grid, &spans, visualStyle, &colPxD, &rowPxD);
  g->wpsWriter = std::thread([hwnd, grid = std::move(grid), spans = std::move(spans),
                              layout = std::move(layout), visualStyle]() {
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    auto* res = new WpsWriteResult;
    res->ok = sendTableToWps(grid, spans, layout, visualStyle, res->error, res->wpsHwnd);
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
  cv::Mat bgr;
  std::wstring err;
};

void clampPreviewPan();
void resetPreviewViewForCurrentImage();

void trimProcessMemory() {
  _heapmin();
  SetProcessWorkingSetSizeEx(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1, 0);
}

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

bool previewCropApplied() {
  return g->imageCleanup.hasValidCrop() &&
         !(g->editBarOpen && g->editTool == AppState::EditTool::Crop);
}

D2D1_SIZE_F previewLogicalSize() {
  if (!g->previewBmp) return D2D1::SizeF(0.0f, 0.0f);
  float w = (g->imgPixelW > 0) ? (float)g->imgPixelW : g->previewBmp->GetSize().width;
  float h = (g->imgPixelH > 0) ? (float)g->imgPixelH : g->previewBmp->GetSize().height;
  if (((g->imageCleanup.rotateQuarter % 4) + 4) % 4 % 2 == 1) std::swap(w, h);
  if (previewCropApplied()) {
    w = std::max(1.0f, w * (g->imageCleanup.cropX1 - g->imageCleanup.cropX0));
    h = std::max(1.0f, h * (g->imageCleanup.cropY1 - g->imageCleanup.cropY0));
  }
  return D2D1::SizeF(w, h);
}

ID2D1Bitmap* activePreviewBitmap() {
  if (!g->editCompareHolding && g->previewEditedBmp && g->imageCleanup.isActive()) {
    return g->previewEditedBmp;
  }
  if (g->editCompareHolding && g->previewOrigWorkBmp && g->imageCleanup.isActive()) {
    return g->previewOrigWorkBmp;
  }
  return g->previewBmp;
}

bool createD2DBitmapFromBgr(const cv::Mat& bgr, ID2D1Bitmap** outBmp) {
  if (!outBmp || bgr.empty() || !g->dc) return false;
  cv::Mat bgra;
  if (bgr.channels() == 3) {
    cv::cvtColor(bgr, bgra, cv::COLOR_BGR2BGRA);
  } else if (bgr.channels() == 1) {
    cv::cvtColor(bgr, bgra, cv::COLOR_GRAY2BGRA);
  } else if (bgr.channels() == 4) {
    bgra = bgr;
  } else {
    return false;
  }
  if (!bgra.isContinuous()) bgra = bgra.clone();
  // Fast path: update existing GPU bitmap in-place when dimensions match (zero reallocation).
  if (*outBmp) {
    const D2D1_SIZE_U sz = (*outBmp)->GetPixelSize();
    if (sz.width == (UINT32)bgra.cols && sz.height == (UINT32)bgra.rows) {
      const D2D1_RECT_U dstRect = D2D1::RectU(0, 0, sz.width, sz.height);
      if (SUCCEEDED((*outBmp)->CopyFromMemory(&dstRect, bgra.data, (UINT32)bgra.step))) {
        return true;
      }
    }
    release(*outBmp);
  }
  D2D1_BITMAP_PROPERTIES props = D2D1::BitmapProperties(
      D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
  HRESULT hr = g->dc->CreateBitmap(D2D1::SizeU((UINT32)bgra.cols, (UINT32)bgra.rows), bgra.data,
                                   (UINT32)bgra.step, &props, outBmp);
  return SUCCEEDED(hr);
}

void stopCleanupWorker() {
  if (!g) return;
  {
    std::lock_guard<std::mutex> lk(g->cleanupMtx);
    g->cleanupWorkerStop = true;
    g->cleanupHasPending = false;
    ++g->cleanupJobGen;
  }
  g->cleanupCv.notify_all();
  if (g->cleanupWorker.joinable()) g->cleanupWorker.join();
  g->cleanupWorkerStarted = false;
}

void cancelPendingCleanupJobs(bool clearWorkerCache = false) {
  if (!g) return;
  bool notify = false;
  {
    std::lock_guard<std::mutex> lk(g->cleanupMtx);
    ++g->cleanupJobGen;
    g->cleanupPendingJob = AppState::CleanupAsyncJob{};
    if (clearWorkerCache && g->cleanupWorkerStarted) {
      g->cleanupPendingJob.clearCacheOnly = true;
      g->cleanupHasPending = true;
      notify = true;
    } else {
      g->cleanupHasPending = false;
    }
  }
  if (notify) g->cleanupCv.notify_one();
}

void startCleanupWorkerIfNeeded() {
  if (!g || g->cleanupWorkerStarted) return;
  g->cleanupWorkerStarted = true;
  g->cleanupWorkerStop = false;
  HWND targetHwnd = g->hwnd;
  g->cleanupWorker = std::thread([targetHwnd]() {
    tr::CleanupPrecompCache workerCache;
    const uchar* lastRawData = nullptr;
    int lastRawW = 0, lastRawH = 0;
    for (;;) {
      AppState::CleanupAsyncJob job;
      {
        std::unique_lock<std::mutex> lk(g->cleanupMtx);
        g->cleanupCv.wait(lk, [&]() { return g->cleanupWorkerStop || g->cleanupHasPending; });
        if (g->cleanupWorkerStop) break;
        job = std::move(g->cleanupPendingJob);
        g->cleanupHasPending = false;
      }
      if (job.clearCacheOnly) {
        workerCache.clear();
        lastRawData = nullptr;
        lastRawW = lastRawH = 0;
        _heapmin();
        continue;
      }
      if (job.rawBgr.empty()) continue;
      if (job.rawBgr.data != lastRawData || job.rawBgr.cols != lastRawW ||
          job.rawBgr.rows != lastRawH) {
        workerCache.clear();
        lastRawData = job.rawBgr.data;
        lastRawW = job.rawBgr.cols;
        lastRawH = job.rawBgr.rows;
      }
      const int rotQ = ((job.cfg.rotateQuarter % 4) + 4) % 4;
      const bool wasValid = workerCache.valid() && workerCache.rotateQuarter == rotQ;
      const bool ok = tr::buildCleanupCache(job.rawBgr, job.cfg.rotateQuarter,
                                            /*maxLongEdge=*/job.maxTex, &workerCache,
                                            /*maxPixels=*/4000000);
      auto* res = new AppState::CleanupAsyncResult();
      res->gen = job.gen;
      res->detectOnly = job.detectOnly;
      res->resetViewAfter = job.resetViewAfter;
      res->cacheOk = ok;
      if (ok) {
        if (!wasValid) {
          res->smartHint = tr::autoDetectInterference(workerCache);
          res->ranAutoDetect = true;
        }
        if (!job.detectOnly && job.cfg.isActive()) {
          res->cleanedBgr = tr::applyImageCleanupFast(workerCache, job.cfg, job.applyCrop);
          uint64_t hk = 14695981039346656037ULL;
          auto mix = [&](uint64_t v) {
            hk ^= v;
            hk *= 1099511628211ULL;
          };
          mix((uint64_t)(uintptr_t)job.rawBgr.data);
          mix((uint64_t)job.rawBgr.cols);
          mix((uint64_t)job.rawBgr.rows);
          mix((uint64_t)rotQ);
          mix((uint64_t)(job.applyCrop ? 1 : 0));
          if (job.applyCrop) {
            mix((uint64_t)cvRound(job.cfg.cropX0 * 10000.0f));
            mix((uint64_t)cvRound(job.cfg.cropY0 * 10000.0f));
            mix((uint64_t)cvRound(job.cfg.cropX1 * 10000.0f));
            mix((uint64_t)cvRound(job.cfg.cropY1 * 10000.0f));
          }
          res->origWorkKey = hk;
          cv::Mat origRef = workerCache.workBgr;
          if (job.applyCrop && !origRef.empty()) {
            const int rw = origRef.cols, rh = origRef.rows;
            const int x0 = std::clamp(cvRound(job.cfg.cropX0 * rw), 0, rw - 1);
            const int y0 = std::clamp(cvRound(job.cfg.cropY0 * rh), 0, rh - 1);
            const int x1 = std::clamp(cvRound(job.cfg.cropX1 * rw), x0 + 1, rw);
            const int y1 = std::clamp(cvRound(job.cfg.cropY1 * rh), y0 + 1, rh);
            origRef = origRef(cv::Rect(x0, y0, x1 - x0, y1 - y0));
          }
          res->origWorkBgr = origRef;
        }
        res->cacheSnapshot = workerCache;
        res->cacheSnapshot.lab.release();  // keep lazy lab isolated per-thread
      }
      if (!targetHwnd || !PostMessageW(targetHwnd, WM_APP_CLEANUP_DONE, 0, (LPARAM)res)) {
        delete res;
      }
    }
  });
}

bool ensurePreviewRawBgr() {
  if (!g) return false;
  if (!g->previewRawBgr.empty()) return true;
  if (g->imagePath.empty()) return false;
  std::wstring err;
  if (g->pdfDoc && g->pdfDoc->isOpen()) {
    return g->pdfDoc->renderPageBgr(g->pdfCurrentPage, 180, 3200, &g->previewRawBgr, &err) &&
           !g->previewRawBgr.empty();
  }
  g->previewRawBgr = tr::decodeImageFile(wideToUtf8(g->imagePath), &err);
  return !g->previewRawBgr.empty();
}

void requestAsyncPreviewCleanup(bool detectOnly, bool resetViewAfter = false) {
  if (!g || !ensurePreviewRawBgr()) return;
  startCleanupWorkerIfNeeded();
  int maxTex = 16384;
  if (g->dc) {
    maxTex = std::clamp<int>((int)g->dc->GetMaximumBitmapSize(), 4096, 16384);
  }
  {
    std::lock_guard<std::mutex> lk(g->cleanupMtx);
    ++g->cleanupJobGen;
    g->cleanupPendingJob.gen = g->cleanupJobGen;
    g->cleanupPendingJob.rawBgr = g->previewRawBgr;
    g->cleanupPendingJob.cfg = g->imageCleanup;
    g->cleanupPendingJob.maxTex = maxTex;
    g->cleanupPendingJob.detectOnly = detectOnly;
    g->cleanupPendingJob.applyCrop = previewCropApplied();
    g->cleanupPendingJob.resetViewAfter = resetViewAfter;
    g->cleanupHasPending = true;
  }
  g->cleanupCv.notify_one();
}

bool ensurePreviewCleanupCache() {
  if (!ensurePreviewRawBgr()) return false;
  const bool wasValid =
      g->previewCleanupCache.valid() &&
      g->previewCleanupCache.rotateQuarter == ((g->imageCleanup.rotateQuarter % 4) + 4) % 4;
  int maxTex = 16384;
  if (g->dc) {
    maxTex = std::clamp<int>((int)g->dc->GetMaximumBitmapSize(), 4096, 16384);
  }
  const bool ok = tr::buildCleanupCache(g->previewRawBgr, g->imageCleanup.rotateQuarter,
                                        /*maxLongEdge=*/maxTex, &g->previewCleanupCache,
                                        /*maxPixels=*/4000000);
  if (ok && !wasValid) {
    g->smartHint = tr::autoDetectInterference(g->previewCleanupCache);
    if (!g->imageCleanup.isActive() && g->smartHint.any() &&
        g->smartBannerKind == AppState::SmartBannerKind::None) {
      g->smartBannerKind = AppState::SmartBannerKind::AutoDetected;
      g->smartBannerText = L"检测到" + g->smartHint.summaryZh;
    }
  }
  return ok;
}

void rebuildEditedPreviewBitmap(bool resetViewAfter = false) {
  if (!g->imageCleanup.isActive() || !g->dc || !ensurePreviewRawBgr()) {
    cancelPendingCleanupJobs();
    release(g->previewEditedBmp);
    release(g->previewOrigWorkBmp);
    g->origWorkBmpKey = 0;
    return;
  }
  requestAsyncPreviewCleanup(/*detectOnly=*/false, resetViewAfter);
}

bool isEditBrushTool() {
  return g->editTool == AppState::EditTool::SmartBrush ||
         g->editTool == AppState::EditTool::PickWatermark ||
         g->editTool == AppState::EditTool::EraseBrush;
}

void applyEditSliderAtX(float x) {
  const D2D1_RECT_F& sr = g->layout.previewEditSlider;
  const float pad = 7.0f;
  const float trackL = sr.left + pad;
  const float trackR = std::max(trackL + 1.0f, sr.right - pad);
  const float t = std::clamp((x - trackL) / (trackR - trackL), 0.0f, 1.0f);
  if (g->editTool == AppState::EditTool::PickWatermark) {
    const float newTol = 10.0f + t * (80.0f - 10.0f);
    if (std::fabs(newTol - g->imageCleanup.tolerance) >= 0.35f) {
      g->imageCleanup.tolerance = newTol;
      if (g->imageCleanup.autoWatermark || !g->imageCleanup.watermarkSamples.empty()) {
        rebuildEditedPreviewBitmap();
      }
    }
  } else {
    g->editBrushRadiusNorm = 0.008f + t * (0.072f - 0.008f);
  }
}

void pushEditUndo() {
  g->editUndoStack.push_back(g->imageCleanup);
  if (g->editUndoStack.size() > 30) {
    g->editUndoStack.erase(g->editUndoStack.begin());
  }
}

void applySmartBannerToAll() {
  if (g->smartBannerKind == AppState::SmartBannerKind::None ||
      g->smartBannerKind == AppState::SmartBannerKind::Notice) return;
  if (!ensurePreviewRawBgr()) return;
  pushEditUndo();
  if (g->smartBannerKind == AppState::SmartBannerKind::AutoDetected) {
    if (g->smartHint.foundRedStamp) g->imageCleanup.autoRedStamp = true;
    if (g->smartHint.foundWatermark) {
      g->imageCleanup.autoWatermark = true;
      g->imageCleanup.userExplicitWatermark = false;
    }
    if (g->smartHint.foundBlueStamp) {
      g->imageCleanup.colorSamples.push_back(g->smartHint.blueStampSample);
    }
  } else if (g->smartBannerKind == AppState::SmartBannerKind::RedStamp) {
    g->imageCleanup.autoRedStamp = true;
  } else if (g->smartBannerKind == AppState::SmartBannerKind::Watermark) {
    if (g->smartBannerWmSample.valid) {
      if (!g->imageCleanup.watermarkSamples.empty() &&
          g->imageCleanup.watermarkSamples.back().connectedOnly &&
          g->imageCleanup.watermarkSamples.back() == g->smartBannerWmSample) {
        g->imageCleanup.watermarkSamples.back().connectedOnly = false;
      } else {
        tr::WatermarkSample globalWm = g->smartBannerWmSample;
        globalWm.connectedOnly = false;
        g->imageCleanup.watermarkSamples.push_back(std::move(globalWm));
      }
    } else {
      g->imageCleanup.autoWatermark = true;
      g->imageCleanup.userExplicitWatermark = true;
    }
  } else if (g->smartBannerKind == AppState::SmartBannerKind::ColorSample) {
    g->imageCleanup.colorSamples.push_back(g->smartBannerSample);
  }
  g->smartBannerKind = AppState::SmartBannerKind::None;
  g->smartBannerText.clear();
  g->editCompareHolding = false;
  rebuildEditedPreviewBitmap();
  syncControlStates();
  layoutUI();
  InvalidateRect(g->hwnd, nullptr, FALSE);
}

void enterCropMode() {
  g->cropBackupConfig = g->imageCleanup;
  g->hasCropBackup = true;
  g->editTool = AppState::EditTool::Crop;
  g->compareSplitMode = false;
  g->editCompareHolding = false;
  g->smartBannerKind = AppState::SmartBannerKind::None;
  if (!g->imageCleanup.hasValidCrop()) {
    g->imageCleanup.hasCrop = true;
    g->imageCleanup.cropX0 = 0.04f;
    g->imageCleanup.cropY0 = 0.04f;
    g->imageCleanup.cropX1 = 0.96f;
    g->imageCleanup.cropY1 = 0.96f;
  }
  rebuildEditedPreviewBitmap();
  syncControlStates();
  layoutUI();
  resetPreviewViewForCurrentImage();
  InvalidateRect(g->hwnd, nullptr, FALSE);
}

void applyCropMode() {
  if (!g->imageCleanup.hasValidCrop()) {
    g->imageCleanup.hasCrop = false;
  }
  if (g->hasCropBackup && g->cropBackupConfig != g->imageCleanup) {
    g->editUndoStack.push_back(g->cropBackupConfig);
    if (g->editUndoStack.size() > 30) g->editUndoStack.erase(g->editUndoStack.begin());
  }
  g->hasCropBackup = false;
  g->editTool = AppState::EditTool::SmartBrush;
  rebuildEditedPreviewBitmap();
  syncControlStates();
  layoutUI();
  resetPreviewViewForCurrentImage();
  InvalidateRect(g->hwnd, nullptr, FALSE);
}

void cancelCropMode() {
  if (g->hasCropBackup) {
    g->imageCleanup = g->cropBackupConfig;
    g->hasCropBackup = false;
  }
  g->editTool = AppState::EditTool::SmartBrush;
  g->previewCleanupCache.clear();
  rebuildEditedPreviewBitmap();
  syncControlStates();
  layoutUI();
  resetPreviewViewForCurrentImage();
  InvalidateRect(g->hwnd, nullptr, FALSE);
}

void undoImageEdit() {
  if (g->editUndoStack.empty()) return;
  g->imageCleanup = g->editUndoStack.back();
  g->editUndoStack.pop_back();
  if (!g->imageCleanup.isActive()) {
    g->editCompareHolding = false;
    g->compareSplitMode = false;
  }
  g->smartBannerKind = AppState::SmartBannerKind::None;
  rebuildEditedPreviewBitmap();
  syncControlStates();
  layoutUI();
  InvalidateRect(g->hwnd, nullptr, FALSE);
}

void resetImageEdit(bool keepBarOpen) {
  g->imageCleanup = tr::ImageCleanupConfig{};
  g->editUndoStack.clear();
  g->previewCleanupCache.clear();
  g->smartHint = tr::SmartCleanupSuggestion{};
  g->smartBannerKind = AppState::SmartBannerKind::None;
  g->smartBannerText.clear();
  g->hasCropBackup = false;
  g->editCompareHolding = false;
  g->compareSplitMode = false;
  g->compareSplitDragging = false;
  g->compareSplitX = 0.5f;
  g->editingStroke = false;
  g->rightRestoringStroke = false;
  g->editingCrop = false;
  g->cropDragMode = AppState::CropDragMode::None;
  g->editSliderDragging = false;
  cancelPendingCleanupJobs(!keepBarOpen);
  release(g->previewEditedBmp);
  release(g->previewOrigWorkBmp);
  g->origWorkBmpKey = 0;
  if (!keepBarOpen) {
    g->editBarOpen = false;
    g->editTool = AppState::EditTool::Pan;
    g->previewRawBgr.release();
    g->layoutBarOpen = false;
    g->layoutDragging = false;
    g->layoutDragMode = AppState::CropDragMode::None;
    g->selectedLayoutBox = -1;
    g->docLayoutBoxes.clear();
    g->layoutUndoStack.clear();
  }
}

int currentLayoutPageIndex() {
  return (g && g->pdfPageCount > 0) ? g->pdfCurrentPage : 0;
}

D2D1_COLOR_F layoutKindColor(const std::string& kind, float alpha) {
  if (kind == "title") return rgba(124, 58, 237, alpha);   // Violet
  if (kind == "table") return rgba(5, 150, 105, alpha);    // Emerald
  if (kind == "formula") return rgba(217, 119, 6, alpha);  // Amber
  if (kind == "chart") return rgba(8, 145, 178, alpha);    // Cyan
  if (kind == "image") return rgba(219, 39, 119, alpha);   // Pink
  if (kind == "ignore") return rgba(220, 38, 38, alpha);   // Crimson Red
  return rgba(37, 99, 235, alpha);                         // Royal Blue ("text")
}

const wchar_t* layoutKindLabel(const std::string& kind) {
  if (kind == "title") return L"标题";
  if (kind == "table") return L"表格";
  if (kind == "formula") return L"公式";
  if (kind == "chart") return L"图表";
  if (kind == "image") return L"插图";
  if (kind == "ignore") return L"忽略";
  return L"正文";
}

std::string layoutKindNext(const std::string& kind) {
  static const char* kOrder[kCtrlLayoutKindCount] = {
      "text", "title", "table", "formula", "chart", "image", "ignore",
  };
  for (int i = 0; i < kCtrlLayoutKindCount; ++i) {
    if (kind == kOrder[i]) return kOrder[(i + 1) % kCtrlLayoutKindCount];
  }
  return "text";
}

void pushLayoutUndo() {
  if (!g) return;
  g->layoutUndoStack.push_back(g->docLayoutBoxes);
  if (g->layoutUndoStack.size() > 50) g->layoutUndoStack.erase(g->layoutUndoStack.begin());
}

void undoLayoutEdit() {
  if (!g || g->layoutUndoStack.empty()) return;
  g->docLayoutBoxes = std::move(g->layoutUndoStack.back());
  g->layoutUndoStack.pop_back();
  if (g->selectedLayoutBox >= (int)g->docLayoutBoxes.size()) {
    g->selectedLayoutBox = -1;
  }
  syncControlStates();
  InvalidateRect(g->hwnd, nullptr, FALSE);
}

void deleteSelectedLayoutBox() {
  if (!g || g->selectedLayoutBox < 0 ||
      g->selectedLayoutBox >= (int)g->docLayoutBoxes.size()) {
    return;
  }
  pushLayoutUndo();
  g->docLayoutBoxes.erase(g->docLayoutBoxes.begin() + g->selectedLayoutBox);
  g->selectedLayoutBox = -1;
  syncControlStates();
  InvalidateRect(g->hwnd, nullptr, FALSE);
}

void startAutoDetectPageLayout() {
  if (!g || g->busy || g->docxConverting || g->layoutDetecting || g->imagePath.empty()) return;
  if (!ensurePreviewRawBgr() || g->previewRawBgr.empty()) {
    setInfoBar(InfoSeverity::Warning, L"当前页面图像尚未就绪，请稍候重试自动版面检测。");
    return;
  }
  if (g->layoutWorker.joinable()) g->layoutWorker.join();
  g->layoutCancel.store(false);
  g->layoutDetecting = true;
  const int pageIdx = currentLayoutPageIndex();
  cv::Mat pageBgr = g->previewRawBgr.clone();
  tr::ModelDirs dirs;
  const std::string base8 = wideToUtf8(g->modelsDir);
  dirs.modelsRoot = base8;
  dirs.ocrDevice = currentOcrDevice();
  if (!base8.empty()) {
    const std::string layoutId =
        g_config.auxLayoutDet.empty() ? std::string("PP-DocLayoutV4") : g_config.auxLayoutDet;
    const std::string cand = base8 + "/" + layoutId;
    const DWORD attr = GetFileAttributesW(tr::widenUtf8(cand + "/model.onnx").c_str());
    if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0) {
      dirs.layoutDet = cand;
    }
  }
  HWND hwnd = g->hwnd;
  std::atomic<bool>* cancelPtr = &g->layoutCancel;
  syncControlStates();
  setInfoBar(InfoSeverity::Info, L"正在自动检测当前页版面区域（PP-DocLayoutV4）...");
  InvalidateRect(g->hwnd, nullptr, FALSE);

  g->layoutWorker = std::thread([pageBgr, dirs, pageIdx, hwnd, cancelPtr]() {
    auto* res = new AppState::LayoutDetectAsyncResult();
    res->pageIndex = pageIdx;
    try {
      res->boxes = tr::detectDocumentPageLayout(pageBgr, dirs, pageIdx, cancelPtr);
      res->ok = true;
    } catch (const tr::Cancelled&) {
      res->error = L"已取消版面检测";
    } catch (const std::exception& e) {
      res->error = utf8ToWide(e.what());
    } catch (...) {
      res->error = L"版面检测异常";
    }
    if (!PostMessageW(hwnd, WM_APP_LAYOUT_DONE, 0, reinterpret_cast<LPARAM>(res))) {
      delete res;
    }
  });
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
      g->previewRawBgr.release();
      g->previewCleanupCache.clear();
      g->imgPixelW = entry.pixelW;
      g->imgPixelH = entry.pixelH;
      if (g->imageCleanup.applyToAllPdfPages && g->imageCleanup.isActive()) {
        rebuildEditedPreviewBitmap();
      } else if (g->editBarOpen) {
        release(g->previewEditedBmp);
        release(g->previewOrigWorkBmp);
        requestAsyncPreviewCleanup(/*detectOnly=*/true);
      } else {
        release(g->previewEditedBmp);
        release(g->previewOrigWorkBmp);
      }
      resetPreviewViewForCurrentImage();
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
    res->ok = doc->renderPageBgr(pageIndex, 180, 3200, &res->bgr, &res->err, cancel.get());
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

bool loadPreviewBitmap(const std::wstring& path, std::wstring* err) {
  stopPdfPreviewRender();
  clearPdfPreviewCache();
  g->pdfDoc.reset();
  release(g->previewBmp);
  release(g->previewEditedBmp);
  release(g->previewOrigWorkBmp);
  g->previewRawBgr.release();
  resetImageEdit(/*keepBarOpen=*/false);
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
      cv::Mat firstBgr;
      int pageCount = 0;
      std::shared_ptr<tr::PdfDoc> openedDoc;
      std::thread renderThread([&]() {
        auto doc = std::make_shared<tr::PdfDoc>(
            tr::PdfDoc::open(wideToUtf8(path), wideToUtf8(pwd), &st, &pdfWhy));
        if (st == tr::PdfOpenStatus::Ok && doc->isOpen()) {
          pageCount = doc->pageCount();
          std::wstring renderWhy;
          if (!doc->renderPageBgr(0, 180, 3200, &firstBgr, &renderWhy)) {
            st = tr::PdfOpenStatus::Error;
            pdfWhy = renderWhy.empty() ? L"PDF 首页渲染失败" : renderWhy;
            firstBgr.release();
          } else {
            openedDoc = std::move(doc);
          }
        }
      });
      renderThread.join();
      if (st == tr::PdfOpenStatus::Ok && !firstBgr.empty() && openedDoc) {
        ID2D1Bitmap* firstBmp = nullptr;
        if (!createD2DBitmapFromBgr(firstBgr, &firstBmp) || !firstBmp) {
          if (err) *err = L"PDF 预览位图创建失败";
          return false;
        }
        const UINT w = (UINT)firstBgr.cols;
        const UINT h = (UINT)firstBgr.rows;
        g->previewBmp = firstBmp;
        g->imgPixelW = w;
        g->imgPixelH = h;
        g->pdfDoc = std::move(openedDoc);
        g->pdfPageCount = pageCount;
        g->pdfCurrentPage = 0;
        g->pdfPassword = std::move(pwd);
        g->previewRawBgr.release();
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
  const std::wstring winPath = tr::toWin32LongPath(path);
  HRESULT hr = g->wic->CreateDecoderFromFilename(winPath.c_str(), nullptr, GENERIC_READ,
                                                 WICDecodeMetadataCacheOnDemand, &decoder);
  if (FAILED(hr)) {
    // CreateDecoderFromFilename surfaces the underlying CreateFile error, so the reason
    // for "cannot load" is available here rather than needing a second probe.
    if (err) {
      switch (hr & 0xFFFF) {
        case ERROR_FILE_NOT_FOUND:
        case ERROR_PATH_NOT_FOUND: *err = L"文件不存在或路径无效"; break;
        case ERROR_FILENAME_EXCED_RANGE: *err = L"文件路径过长"; break;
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
      HRESULT bmpHr = g->dc->CreateBitmapFromWicBitmap(converter, nullptr, &g->previewBmp);
      if (FAILED(bmpHr) && (isDeviceLostHr(bmpHr) || !g->usingWarpRender)) {
        discardDeviceResources("load_preview_bitmap_failed", bmpHr, true);
        createDeviceResources();
        if (g->dc) {
          bmpHr = g->dc->CreateBitmapFromWicBitmap(converter, nullptr, &g->previewBmp);
        }
      }
      ok = SUCCEEDED(bmpHr);
    }
  }
  if (!ok && err) *err = L"文件已损坏或格式不受支持";
  release(converter);
  release(frame);
  release(decoder);
  g->previewRawBgr.release();
  return ok;
}

void reloadPreviewAfterDeviceReset() {
  if (!g->needReloadPreviewAfterDeviceReset || !g->dc) return;
  g->needReloadPreviewAfterDeviceReset = false;
  if (g->imagePath.empty()) return;

  if (g->pdfDoc && g->pdfDoc->isOpen()) {
    startPdfPageRender(g->pdfCurrentPage);
    return;
  }

  ensureWic();
  if (!g->wic) return;
  IWICBitmapDecoder* decoder = nullptr;
  IWICBitmapFrameDecode* frame = nullptr;
  IWICFormatConverter* converter = nullptr;
  const std::wstring winPath = tr::toWin32LongPath(g->imagePath);
  if (SUCCEEDED(g->wic->CreateDecoderFromFilename(winPath.c_str(), nullptr, GENERIC_READ,
                                                  WICDecodeMetadataCacheOnDemand, &decoder)) &&
      SUCCEEDED(decoder->GetFrame(0, &frame))) {
    UINT w = 0, h = 0;
    frame->GetSize(&w, &h);
    if (SUCCEEDED(g->wic->CreateFormatConverter(&converter)) &&
        SUCCEEDED(converter->Initialize(frame, GUID_WICPixelFormat32bppPBGRA,
                                        WICBitmapDitherTypeNone, nullptr, 0.0,
                                        WICBitmapPaletteTypeCustom))) {
      ID2D1Bitmap* newBmp = nullptr;
      if (SUCCEEDED(g->dc->CreateBitmapFromWicBitmap(converter, nullptr, &newBmp))) {
        release(g->previewBmp);
        g->previewBmp = newBmp;
        g->imgPixelW = w;
        g->imgPixelH = h;
        rebuildEditedPreviewBitmap();
      }
    }
  }
  release(converter);
  release(frame);
  release(decoder);
}

void clearTableResult() {
  g->tables.clear();
  g->tableMetas.clear();
  g->activeTable = 0;
  g->grid.clear();
  g->spans.clear();
  g->aligns.clear();
  g->cellConf.clear();
  g->cellBoxes.clear();
  g->cellMeta.clear();
  g->cellSumMismatch.clear();
  g->activeProofreadReport = tr::proofread::SheetProofreadReport{};
  g->suspiciousCellCount = 0;
  g->workbookSuspiciousCount = 0;
  g->sheetLayout = tr::SheetLayout{};
  g->rawColPx.clear();
  g->rawRowPx.clear();
  g->colWidths.clear();
  g->rowHeights.clear();
  g->tableZoom = 1.0f;
  g->tableFitMode = false;
  g->scrollX = g->scrollY = 0.0f;
  g->maxScrollX = g->maxScrollY = 0.0f;
  g->vThumbRect = D2D1::RectF(0, 0, 0, 0);
  g->hThumbRect = D2D1::RectF(0, 0, 0, 0);
  g->vThumbHot = g->vThumbDown = false;
  g->hThumbHot = g->hThumbDown = false;
  g->hoverRow = g->hoverCol = -1;
  g->selRow = g->selCol = -1;
  g->selEndRow = g->selEndCol = -1;
  g->gridDrag = AppState::GridDragMode::None;
  g->fillEndRow = g->fillEndCol = -1;
  g->fillHandleRect = D2D1::RectF(0, 0, 0, 0);
  g->cellEditing = false;
  g->cellEditInFormulaBar = false;
  g->editRow = g->editCol = -1;
  g->editText.clear();
  g->editOriginalText.clear();
  g->imeCompStr.clear();
  g->cellEditUndoStack.clear();
  g->cellEditRedoStack.clear();
  g->editCaret = g->editSelAnchor = 0;
  g->editDraggingText = false;
  g->formulaScrollX = 0.0f;
  g->activeCellEditorRect = D2D1::RectF(0, 0, 0, 0);
  g->tableUndoStack.clear();
  g->tableRedoStack.clear();
  g->tableHistories.clear();
  g->currentWorkspaceRev = 0;
  g->savedWorkspaceRev = 0;
  g->draftDirty = false;
}

bool exportXlsxDialog();
bool tableContentMatchesSnapshot(const tr::table_edit::TableSnapshot& snap);
void commitCellEdit(bool pushUndo);

bool hasUnsavedTableEdits() {
  if (!g || g->tables.empty()) return false;
  if (g->cellEditing) commitCellEdit();
  if (g->currentWorkspaceRev == 0 || g->currentWorkspaceRev == g->savedWorkspaceRev) {
    // Also check if any table differs from its original snapshot
    bool anyDiff = false;
    for (size_t i = 0; i < g->tables.size() && i < g->tableHistories.size(); ++i) {
      if (!g->tableHistories[i].hasOriginal) continue;
      if (g->tables[i].grid != g->tableHistories[i].original.grid ||
          g->tables[i].aligns != g->tableHistories[i].original.aligns) {
        anyDiff = true;
        break;
      }
      if (i < g->tableMetas.size() && !g->tableHistories[i].original.meta.empty() &&
          g->tableMetas[i] != g->tableHistories[i].original.meta) {
        anyDiff = true;
        break;
      }
    }
    if (!anyDiff) return false;
  }
  return g->currentWorkspaceRev != g->savedWorkspaceRev;
}

// SAVE-01: Unified unsaved-work guard for close, exit, update-restart, clear, open-next,
// paste, global hotkey, and batch replacement. Returns true if caller may proceed.
bool confirmDiscardOrSaveUnsaved(const wchar_t* actionLabel) {
  if (!g || !g->hwnd || !g->autoExportPath.empty() || g->autoCopyAndExit) return true;
  if (!hasUnsavedTableEdits()) return true;
  const std::wstring msg =
      std::wstring(L"当前工作区存在尚未导出保存的表格修改或校对记录。\n\n执行「") +
      (actionLabel ? actionLabel : L"此操作") +
      L"」前，是否先导出为 Excel (.xlsx) 保存？\n\n"
      L"· 点击「是」：导出保存（取消保存或导出失败将留在当前窗口）\n"
      L"· 点击「否」：放弃未保存的修改并继续\n"
      L"· 点击「取消」：返回当前窗口";
  const int ans = MessageBoxW(g->hwnd, msg.c_str(), L"未保存的表格修改",
                              MB_YESNOCANCEL | MB_ICONWARNING);
  if (ans == IDCANCEL) return false;
  if (ans == IDYES) {
    return exportXlsxDialog();
  }
  return true;
}

void ensureWorkingMetaAligned() {
  if (!g) return;
  const int R = (int)g->grid.size();
  const int C = tr::table_edit::gridCols(g->grid);
  g->cellMeta.resize((size_t)R);
  for (int r = 0; r < R; ++r) {
    if ((int)g->cellMeta[(size_t)r].size() < C) g->cellMeta[(size_t)r].resize((size_t)C);
    if ((int)g->cellMeta[(size_t)r].size() > C) g->cellMeta[(size_t)r].resize((size_t)C);
  }
}

void syncConfAndBoxesFromMeta() {
  if (!g) return;
  ensureWorkingMetaAligned();
  const int R = (int)g->grid.size();
  const int C = tr::table_edit::gridCols(g->grid);
  g->cellConf.assign((size_t)R, std::vector<float>((size_t)C, -1.0f));
  g->cellBoxes.assign((size_t)R, std::vector<tr::CellNormRect>((size_t)C));
  for (int r = 0; r < R; ++r) {
    for (int c = 0; c < C; ++c) {
      const auto& m = g->cellMeta[(size_t)r][(size_t)c];
      g->cellConf[(size_t)r][(size_t)c] = m.modelConf;
      if (m.origin.hasExactBox) g->cellBoxes[(size_t)r][(size_t)c] = m.origin.normBox;
    }
  }
}

void markWorkspaceDirty() {
  if (!g) return;
  ++g->currentWorkspaceRev;
  g->draftDirty = true;
  if (g->firstDirtyTick == 0) g->firstDirtyTick = GetTickCount64();
  if (g->hwnd && g->autoSaveDrafts) {
    SetTimer(g->hwnd, kDraftAutoSaveTimerId, kDraftAutoSaveMs, nullptr);
  }
}

tr::workspace::DocumentSession buildCurrentDocumentSession() {
  tr::workspace::DocumentSession doc;
  doc.documentId = g->docSessionId;
  doc.activeTaskGen = g->activeTaskGen;
  doc.savedCompositeRev = g->savedWorkspaceRev;
  doc.sourcePath = wideToUtf8(g->imagePath);
  doc.sourceFingerprint = g->activeSourceFingerprint;
  doc.pageRange = g->pdfOpts.pageRange;
  doc.isSensitive = g->activeDocSensitive;
  doc.isClipboardSource = g->activeDocClipboard;
  doc.activeSheet = g->activeTable;
  doc.sheets.resize(g->tables.size());
  for (size_t i = 0; i < g->tables.size(); ++i) {
    auto& sc = doc.sheets[i];
    sc.current.sheetName = g->tables[i].sheetName;
    sc.current.grid = g->tables[i].grid;
    sc.current.spans = g->tables[i].spans;
    sc.current.aligns = g->tables[i].aligns;
    if (i < g->tableMetas.size()) sc.current.meta = g->tableMetas[i];
    sc.current.rawColPx.clear();
    sc.current.rawColPx.reserve(g->tables[i].colPx.size());
    for (double v : g->tables[i].colPx) sc.current.rawColPx.push_back(static_cast<float>(v));
    sc.current.rawRowPx.clear();
    sc.current.rawRowPx.reserve(g->tables[i].rowPx.size());
    for (double v : g->tables[i].rowPx) sc.current.rawRowPx.push_back(static_cast<float>(v));
    sc.current.revision = g->currentWorkspaceRev;
    if (i < g->tableHistories.size() && g->tableHistories[i].hasOriginal) {
      sc.hasOriginal = true;
      sc.original.sheetName = g->tables[i].sheetName;
      sc.original.grid = g->tableHistories[i].original.grid;
      sc.original.spans = g->tableHistories[i].original.spans;
      sc.original.aligns = g->tableHistories[i].original.aligns;
      sc.original.meta = g->tableHistories[i].original.meta;
      sc.original.rawColPx = g->tableHistories[i].original.rawColPx;
      sc.original.rawRowPx = g->tableHistories[i].original.rawRowPx;
      sc.original.revision = 1;
    }
  }
  return doc;
}

void saveDraftSnapshotIfAllowed() {
  if (!g || !g->draftDirty || g->tables.empty() || g->busy) return;
  tr::workspace_io::DraftPolicy pol;
  pol.autoSaveEnabled = g->autoSaveDrafts;
  pol.strictNoDiskMode = !g->persistSettings;
  pol.allowSensitivePersist = g->allowSensitiveDrafts;
  const auto doc = buildCurrentDocumentSession();
  if (!pol.canPersist(doc)) {
    g->draftDirty = false;
    return;
  }
  if (g->draftSessionPath.empty()) {
    const std::wstring dir = tr::exeDir() + L"\\drafts";
    CreateDirectoryW(dir.c_str(), nullptr);
    g->draftSessionPath =
        dir + L"\\session_" + std::to_wstring(GetCurrentProcessId()) + L".s2ew";
  }
  std::wstring err;
  const bool ok = tr::workspace_io::saveWorkspaceFile(
      wideToUtf8(g->draftSessionPath), doc, pol, APP_VERSION_STRING,
      "pid-" + std::to_string(GetCurrentProcessId()), &err, /*isExplicitUserSave=*/false);
  g->lastDraftSaveTick = GetTickCount64();
  if (ok) {
    g->draftDirty = false;
    g->firstDirtyTick = 0;
    g->draftSaveFailed = false;
  } else {
    g->draftSaveFailed = true;
    TR_LOG_WARN("gui", "draft autosave failed: %s", wideToUtf8(err).c_str());
  }
}

void cleanupCurrentSessionDraft() {
  if (!g || g->draftSessionPath.empty()) return;
  DeleteFileW(g->draftSessionPath.c_str());
  DeleteFileW((g->draftSessionPath + L".bak").c_str());
}

void loadImageFromPath(const std::wstring& path, bool keepPdfPageRange) {
  if (g->busy || g->docxConverting) return;
  if (!confirmDiscardOrSaveUnsaved(L"打开新文件")) return;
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
  ++g->docSessionId;
  ++g->activeTaskGen;
  g->imagePath = path;
  g->activeDocClipboard = (!g->tempClipboardFile.empty() && g->tempClipboardFile == path);
  g->activeDocSensitive = !g->pdfPassword.empty();
  g->activeSourceFingerprint = tr::workspace_io::computeSourceFingerprint(wideToUtf8(path));
  resetImageEdit(/*keepBarOpen=*/false);
  g->previewFitMode = true;
  g->previewZoom = 1.0f;
  g->previewPanX = g->previewPanY = 0.0f;
  clearTableResult();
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
  resetPreviewViewForCurrentImage();
  InvalidateRect(g->hwnd, nullptr, FALSE);
}

void clearImage() {
  if (g->busy || g->docxConverting) return;
  if (!confirmDiscardOrSaveUnsaved(L"清空当前文档")) return;
  ++g->docSessionId;
  ++g->activeTaskGen;
  stopPdfPreviewRender();
  clearPdfPreviewCache();
  g->pdfDoc.reset();
  resetImageEdit(/*keepBarOpen=*/false);
  g->previewRawBgr.release();
  release(g->previewBmp);
  if (!g->tempClipboardFile.empty()) {
    DeleteFileW(g->tempClipboardFile.c_str());
    g->tempClipboardFile.clear();
  }
  g->imagePath.clear();
  g->batchQueue.clear();
  g->imgPixelW = g->imgPixelH = 0;
  g->pdfPageCount = 0;
  g->pdfCurrentPage = 0;
  g->pdfPassword.clear();
  g->pdfOpts.pageRange.clear();
  g->activeDocSensitive = false;
  g->activeDocClipboard = false;
  g->activeSourceFingerprint.clear();
  if (Ctrl* rangeEdit = findCtrl(kCtrlPdfRangeEdit)) {
    rangeEdit->text.clear();
    rangeEdit->caret = 0;
  }
  g->previewFitMode = true;
  g->previewZoom = 1.0f;
  g->previewPanX = g->previewPanY = 0.0f;
  clearTableResult();
  cleanupCurrentSessionDraft();
  g->progressPhase = ProgressPhase::None;
  g->progressPct = 0;
  g->animProgressPct = 0.0f;
  g->progressStage.clear();
  clearInfoBar();
  layoutUI();
  InvalidateRect(g->hwnd, nullptr, FALSE);
  trimProcessMemory();
}

// Copies one of the detected tables into the existing working fields so all the drawing,
// selection and clipboard/WPS code keeps operating on a single active grid.
void recomputeProofreadSignals() {
  if (!g) return;
  ensureWorkingMetaAligned();
  syncConfAndBoxesFromMeta();
  const int R = (int)g->grid.size();
  const int C = tr::table_edit::gridCols(g->grid);

  tr::proofread::SheetProofreadInput activeIn;
  activeIn.sheetIdx = std::max(0, g->activeTable);
  activeIn.sheetName = (g->activeTable >= 0 && g->activeTable < (int)g->tables.size())
                           ? g->tables[(size_t)g->activeTable].sheetName
                           : "Sheet1";
  activeIn.grid = &g->grid;
  activeIn.spans = &g->spans;
  activeIn.meta = &g->cellMeta;
  activeIn.enableFinancialRules = true;
  g->activeProofreadReport = tr::proofread::analyzeSheet(activeIn);

  g->cellSumMismatch.assign((size_t)R, std::vector<bool>((size_t)C, false));
  for (const auto& f : g->activeProofreadReport.flagged) {
    if (f.hasSumMismatch && f.row >= 0 && f.row < R && f.col >= 0 && f.col < C) {
      g->cellSumMismatch[(size_t)f.row][(size_t)f.col] = true;
    }
  }
  g->suspiciousCellCount = static_cast<int>(g->activeProofreadReport.flagged.size());

  // Aggregate total flagged cells across the entire workbook (REV-01: explicit sheet vs workbook scope)
  int wbTotal = g->suspiciousCellCount;
  for (size_t i = 0; i < g->tables.size(); ++i) {
    if ((int)i == g->activeTable) continue;
    tr::proofread::SheetProofreadInput si;
    si.sheetIdx = static_cast<int>(i);
    si.sheetName = g->tables[i].sheetName;
    si.grid = &g->tables[i].grid;
    si.spans = &g->tables[i].spans;
    if (i < g->tableMetas.size() && !g->tableMetas[i].empty()) si.meta = &g->tableMetas[i];
    else si.legacyConf = &g->tables[i].cellConf;
    si.enableFinancialRules = true;
    wbTotal += static_cast<int>(tr::proofread::analyzeSheet(si).flagged.size());
  }
  g->workbookSuspiciousCount = wbTotal;
}

void activateTable(int idx) {
  if (idx < 0 || idx >= (int)g->tables.size()) return;
  if (g->cellEditing) {
    commitCellEdit();
  }
  if (g->activeTable >= 0 && g->activeTable < (int)g->tableHistories.size() &&
      g->activeTable != idx) {
    g->tableHistories[(size_t)g->activeTable].undoStack = std::move(g->tableUndoStack);
    g->tableHistories[(size_t)g->activeTable].redoStack = std::move(g->tableRedoStack);
    if (g->activeTable < (int)g->tableMetas.size()) {
      g->tableMetas[(size_t)g->activeTable] = g->cellMeta;
    }
  }
  g->activeTable = idx;
  const tr::TableResult& t = g->tables[(size_t)idx];
  g->grid = t.grid;
  g->spans = t.spans;
  g->aligns = t.aligns;
  if (idx < (int)g->tableMetas.size() && !g->tableMetas[(size_t)idx].empty()) {
    g->cellMeta = g->tableMetas[(size_t)idx];
  } else {
    tr::workspace::TableState initTs;
    initTs.grid = t.grid;
    initTs.spans = t.spans;
    initTs.initMetaFromRecognition(t.cellConf, t.cellBoxes, 0, idx);
    g->cellMeta = std::move(initTs.meta);
    if (g->tableMetas.size() <= (size_t)idx) g->tableMetas.resize((size_t)idx + 1);
    g->tableMetas[(size_t)idx] = g->cellMeta;
  }
  recomputeProofreadSignals();
  g->rawColPx.clear();
  g->rawColPx.reserve(t.colPx.size());
  for (double v : t.colPx) g->rawColPx.push_back((float)v);
  g->rawRowPx.clear();
  g->rawRowPx.reserve(t.rowPx.size());
  for (double v : t.rowPx) g->rawRowPx.push_back((float)v);
  g->sheetLayout = tr::SheetLayout::autoFit(t.grid, &t.spans, g->xlsxVisualStyle, &t.colPx,
                                            &t.rowPx);
  recomputeColumnWidths();
  g->scrollX = g->scrollY = 0.0f;
  g->hoverRow = g->hoverCol = -1;
  g->selRow = g->grid.empty() ? -1 : 0;
  g->selCol = (g->grid.empty() || g->colWidths.empty()) ? -1 : 0;
  g->selEndRow = g->selRow;
  g->selEndCol = g->selCol;
  g->gridDrag = AppState::GridDragMode::None;
  g->fillEndRow = g->fillEndCol = -1;
  g->fillHandleRect = D2D1::RectF(0, 0, 0, 0);
  g->cellEditing = false;
  g->cellEditInFormulaBar = false;
  g->editRow = g->editCol = -1;
  g->editText.clear();
  g->editOriginalText.clear();
  g->imeCompStr.clear();
  g->cellEditUndoStack.clear();
  g->cellEditRedoStack.clear();
  g->editCaret = g->editSelAnchor = 0;
  g->editDraggingText = false;
  g->formulaScrollX = 0.0f;
  g->activeCellEditorRect = D2D1::RectF(0, 0, 0, 0);
  if (idx >= 0 && idx < (int)g->tableHistories.size()) {
    g->tableUndoStack = std::move(g->tableHistories[(size_t)idx].undoStack);
    g->tableRedoStack = std::move(g->tableHistories[(size_t)idx].redoStack);
  } else {
    g->tableUndoStack.clear();
    g->tableRedoStack.clear();
  }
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
  const std::wstring winOutPath = tr::toWin32LongPath(outPath);
  if (SUCCEEDED(g->wic->CreateStream(&stream)) &&
      SUCCEEDED(stream->InitializeFromFilename(winOutPath.c_str(), GENERIC_WRITE)) &&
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
  if (g->busy || g->docxConverting) return;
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
void loadBatchPaths(const std::vector<std::wstring>& paths) {
  if (paths.empty() || g->busy || g->docxConverting) return;
  loadImageFromPath(paths[0]);
  if (paths.size() > 1) {
    g->batchQueue = paths;
    setInfoBar(InfoSeverity::Info,
               L"已加入批量队列（共 " + std::to_wstring(paths.size()) +
                   L" 个文件），点击「开始识别」将依次识别并合并为多工作表。");
  } else {
    g->batchQueue.clear();
  }
}

void openImageDialog() {
  if (g->busy || g->docxConverting) return;
  IFileOpenDialog* dlg = nullptr;
  if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                              IID_PPV_ARGS(&dlg)))) {
    setInfoBar(InfoSeverity::Error, L"无法打开文件选择对话框。");
    return;
  }
  DWORD opts = 0;
  if (SUCCEEDED(dlg->GetOptions(&opts))) {
    dlg->SetOptions(opts | FOS_ALLOWMULTISELECT);
  }
  COMDLG_FILTERSPEC filters[] = {
      {L"图片和 PDF 文件 (*.png;*.jpg;*.bmp;*.webp;*.tif;*.pdf)",
       L"*.png;*.jpg;*.jpeg;*.bmp;*.webp;*.tif;*.tiff;*.pdf"},
      {L"PDF 文档 (*.pdf)", L"*.pdf"},
      {L"图片文件 (*.png;*.jpg;*.bmp;*.webp;*.tif)",
       L"*.png;*.jpg;*.jpeg;*.bmp;*.webp;*.tif;*.tiff"},
      {L"所有文件 (*.*)", L"*.*"},
  };
  dlg->SetTitle(L"选择要识别的表格图片或 PDF（支持多选批量识别）");
  dlg->SetFileTypes(ARRAYSIZE(filters), filters);
  if (SUCCEEDED(dlg->Show(g->hwnd))) {
    IShellItemArray* items = nullptr;
    if (FAILED(dlg->GetResults(&items))) {
      setInfoBar(InfoSeverity::Error, L"无法读取所选文件。");
    } else {
      DWORD count = 0;
      items->GetCount(&count);
      std::vector<std::wstring> selected;
      selected.reserve(count);
      for (DWORD i = 0; i < count; ++i) {
        IShellItem* item = nullptr;
        if (SUCCEEDED(items->GetItemAt(i, &item))) {
          PWSTR path = nullptr;
          if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
            std::wstring wpath = path;
            CoTaskMemFree(path);
            if (isSupportedImagePath(wpath)) selected.push_back(std::move(wpath));
          }
          release(item);
        }
      }
      release(items);
      if (!selected.empty()) {
        loadBatchPaths(selected);
        if (g->autoRecognize && !g->imagePath.empty()) startRecognition();
      }
    }
  }
  release(dlg);
}

// Writes every detected table: one worksheet per table, or the single-sheet writer when
// there is only one (keeps the Golden-equivalent output path).
bool writeAllTablesXlsx(const std::wstring& path, bool useDefaultOptions = false) {
  if (g->cellEditing) commitCellEdit();
  if (g->tables.empty()) return false;
  const uint64_t frozenRev = g->currentWorkspaceRev;
  tr::XlsxOptions opt;
  if (!useDefaultOptions) {
    opt.smartTypes = g->xlsxSmartTypes;
    opt.visualStyle = g->xlsxVisualStyle;
    opt.verifySums = g->xlsxVerifySums;
    opt.writeSumFormulas = g->xlsxWriteSumFormulas;
    opt.freezeHeader = g->xlsxVisualStyle;
    opt.printFitWidth = g->xlsxVisualStyle;
  }
  std::vector<tr::SheetLayout> layouts;
  layouts.reserve(g->tables.size());
  std::vector<std::vector<std::vector<bool>>> forceTextMasks(g->tables.size());
  std::vector<tr::SheetSpec> sheets;
  sheets.reserve(g->tables.size());
  for (size_t i = 0; i < g->tables.size(); ++i) {
    layouts.push_back(tr::SheetLayout::autoFit(g->tables[i].grid, &g->tables[i].spans,
                                               opt.visualStyle, &g->tables[i].colPx,
                                               &g->tables[i].rowPx));
    const std::string name =
        !g->tables[i].sheetName.empty()
            ? g->tables[i].sheetName
            : (g->tables.size() == 1 ? std::string("Sheet1") : "Sheet" + std::to_string(i + 1));
    tr::SheetSpec spec;
    spec.name = name;
    spec.rows = &g->tables[i].grid;
    spec.spans = &g->tables[i].spans;
    spec.layout = &layouts[i];
    spec.aligns = g->tables[i].aligns.empty() ? nullptr : &g->tables[i].aligns;
    if (opt.visualStyle && !g->tables[i].cellStyles.empty()) {
      spec.cellStyles = &g->tables[i].cellStyles;
    }
    if (opt.highlightLowConf && !g->tables[i].cellConf.empty()) {
      spec.cellConf = &g->tables[i].cellConf;
    }
    // REV-03: honor user-explicit preserve-as-text cells across every export path.
    if (i < g->tableMetas.size() && !g->tableMetas[i].empty()) {
      bool anyForced = false;
      forceTextMasks[i].resize(g->tableMetas[i].size());
      for (size_t r = 0; r < g->tableMetas[i].size(); ++r) {
        forceTextMasks[i][r].resize(g->tableMetas[i][r].size(), false);
        for (size_t c = 0; c < g->tableMetas[i][r].size(); ++c) {
          if (g->tableMetas[i][r][c].userForceText) {
            forceTextMasks[i][r][c] = true;
            anyForced = true;
          }
        }
      }
      if (anyForced) spec.forceTextMask = &forceTextMasks[i];
    }
    sheets.push_back(spec);
  }
  tr::writeTablesByExtension(wideToUtf8(path), sheets, opt);
  // OUT-01: mark saved ONLY if this was a full workbook export and no concurrent edit occurred
  if (tr::detectExportFormat(wideToUtf8(path)) == tr::ExportFormat::Xlsx &&
      g->currentWorkspaceRev == frozenRev) {
    g->savedWorkspaceRev = frozenRev;
  }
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
  COMDLG_FILTERSPEC filters[] = {
      {L"Excel 工作簿 (*.xlsx)", L"*.xlsx"},
      {L"Markdown 表格 (*.md)", L"*.md"},
      {L"纯文本 / TSV (*.txt)", L"*.txt"},
      {L"仅导出表格为 Word (*.docx)", L"*.docx"},
  };
  dlg->SetTitle(L"导出表格识别结果");
  dlg->SetFileTypes(ARRAYSIZE(filters), filters);
  dlg->SetFileTypeIndex(1);
  dlg->SetDefaultExtension(L"xlsx");

  std::wstring defaultName = L"table";
  if (!g->imagePath.empty()) {
    std::wstring base = fileNameFromPath(g->imagePath);
    size_t dot = base.find_last_of(L'.');
    if (dot != std::wstring::npos) base = base.substr(0, dot);
    if (!base.empty()) defaultName = base;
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

struct DocxConvertAsyncResult {
  bool ok = false;
  std::wstring outPath;
  tr::DocWriteStats stats;
  std::wstring error;
};

void startConvertToDocxDialog() {
  if (!g || g->busy || g->docxConverting || g->imagePath.empty()) return;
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

  IFileSaveDialog* dlg = nullptr;
  if (FAILED(CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER,
                              IID_PPV_ARGS(&dlg)))) {
    setInfoBar(InfoSeverity::Error, L"无法打开保存对话框。");
    return;
  }
  COMDLG_FILTERSPEC filters[] = {
      {L"Word 整页还原文档 (*.docx)", L"*.docx"},
  };
  dlg->SetTitle(L"整页文档转换为 Word (.docx)");
  dlg->SetFileTypes(ARRAYSIZE(filters), filters);
  dlg->SetFileTypeIndex(1);
  dlg->SetDefaultExtension(L"docx");

  std::wstring defaultName = L"document";
  std::wstring base = fileNameFromPath(g->imagePath);
  size_t dot = base.find_last_of(L'.');
  if (dot != std::wstring::npos) base = base.substr(0, dot);
  if (!base.empty()) defaultName = base;
  dlg->SetFileName(defaultName.c_str());

  std::wstring outPath;
  if (SUCCEEDED(dlg->Show(g->hwnd))) {
    IShellItem* item = nullptr;
    if (SUCCEEDED(dlg->GetResult(&item))) {
      PWSTR path = nullptr;
      if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
        outPath = path;
        CoTaskMemFree(path);
      }
      release(item);
    }
  }
  release(dlg);
  if (outPath.empty()) return;

  const std::string inUtf8 = wideToUtf8(g->imagePath);
  const std::string outUtf8 = wideToUtf8(outPath);
  tr::ModelDirs dirs;
  const std::string base8 = wideToUtf8(g->modelsDir);
  if (!base8.empty()) {
    dirs.modelsRoot = base8;
    auto hasModelYml = [&](const std::string& sub) -> bool {
      if (sub.empty()) return false;
      const std::wstring yml = g->modelsDir + L"\\" + utf8ToWide(sub) + L"\\inference.yml";
      const DWORD attr = GetFileAttributesW(yml.c_str());
      return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
    };
    auto resolveModelSub = [&](int comboId, const std::vector<ModelChoice>& choices,
                               std::initializer_list<const char*> fallbacks) -> std::string {
      if (Ctrl* c = findCtrl(comboId)) {
        if (c->sel >= 0 && c->sel < (int)choices.size()) {
          const std::string picked = wideToUtf8(choices[c->sel].dir);
          if (hasModelYml(picked)) return base8 + "/" + picked;
        }
      }
      for (const auto& ch : choices) {
        const std::string sub = wideToUtf8(ch.dir);
        if (hasModelYml(sub)) return base8 + "/" + sub;
      }
      for (const char* fb : fallbacks) {
        if (hasModelYml(fb)) return base8 + "/" + fb;
      }
      if (!choices.empty()) return base8 + "/" + wideToUtf8(choices[0].dir);
      return base8 + "/" + *fallbacks.begin();
    };
    dirs.structure =
        resolveModelSub(kCtrlComboStruct, g_config.structure, {"SLANet_plus", "SLANet"});
    dirs.det = resolveModelSub(kCtrlComboDet, g_config.det,
                               {"PP-OCRv6_medium_det", "PP-OCRv6_small_det",
                                "PP-OCRv5_server_det", "PP-OCRv5_mobile_det"});
    dirs.rec = resolveModelSub(kCtrlComboRec, g_config.rec,
                               {"PP-OCRv6_small_rec", "PP-OCRv6_medium_rec",
                                "PP-OCRv5_server_rec", "PP-OCRv5_mobile_rec"});
    dirs.tableCls = base8 + "/" +
                    (g_config.auxTableCls.empty() ? std::string("PP-LCNet_x1_0_table_cls")
                                                  : g_config.auxTableCls);
    dirs.wiredCell = base8 + "/" +
                     (g_config.auxCellWired.empty() ? std::string("RT-DETR-L_wired_table_cell_det")
                                                    : g_config.auxCellWired);
    dirs.wirelessCell =
        base8 + "/" +
        (g_config.auxCellWireless.empty() ? std::string("RT-DETR-L_wireless_table_cell_det")
                                          : g_config.auxCellWireless);
    auto hasReadySub = [&](const char* sub) {
      const std::string p = base8 + "/" + sub;
      auto hasF = [&](const char* f) {
        const DWORD attr = GetFileAttributesW(tr::widenUtf8(p + "/" + f).c_str());
        return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
      };
      return hasF("inference.yml") &&
             (hasF("model.onnx") || hasF("inference.onnx") || hasF("inference.json") ||
              hasF("inference.pdmodel"));
    };
    dirs.docOri = base8 + "/" +
                  (g_config.auxDocOri.empty() ? std::string("PP-LCNet_x1_0_doc_ori")
                                              : g_config.auxDocOri);
    const std::string layoutId =
        g_config.auxLayoutDet.empty() ? std::string("PP-DocLayoutV4") : g_config.auxLayoutDet;
    dirs.layoutDet = base8 + "/" +
                     (hasReadySub(layoutId.c_str()) || !hasReadySub("PP-DocLayout_plus-L")
                          ? layoutId
                          : std::string("PP-DocLayout_plus-L"));
    dirs.wiredStructure = base8 + "/SLANeXt_wired";
    if (hasReadySub("SLANeXt_wireless")) dirs.wirelessStructure = base8 + "/SLANeXt_wireless";
    auto hasOnnxSub = [&](const std::string& sub) {
      if (sub.empty()) return false;
      const DWORD attr = GetFileAttributesW(tr::widenUtf8(base8 + "/" + sub + "/model.onnx").c_str());
      return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
    };
    const std::string uvdocId = g_config.auxUvdoc.empty() ? std::string("UVDoc") : g_config.auxUvdoc;
    const std::string tlOriId = g_config.auxTextlineOri.empty()
                                    ? std::string("PP-LCNet_x1_0_textline_ori")
                                    : g_config.auxTextlineOri;
    const std::string wiredSegId = g_config.auxWiredLineSeg.empty()
                                       ? std::string("WiredLineUNet")
                                       : g_config.auxWiredLineSeg;
    const std::string srId =
        g_config.auxSuperRes.empty() ? std::string("RealESRGAN_x4v3") : g_config.auxSuperRes;
    const std::string wmDetId = g_config.auxWatermarkDet.empty()
                                    ? std::string("WatermarkDet_YOLO11")
                                    : g_config.auxWatermarkDet;
    const std::string lamaId = g_config.auxLama.empty() ? std::string("LaMa") : g_config.auxLama;
    const std::string formulaId = g_config.auxFormulaRec.empty()
                                      ? std::string("PP-FormulaNet_plus-M")
                                      : g_config.auxFormulaRec;
    if (hasReadySub(uvdocId.c_str())) dirs.uvdoc = base8 + "/" + uvdocId;
    dirs.textlineOri = base8 + "/" + tlOriId;
    dirs.wiredLineSeg = base8 + "/" + wiredSegId;
    if (hasOnnxSub(srId)) dirs.superRes = base8 + "/" + srId;
    if (hasOnnxSub(wmDetId)) dirs.watermarkDet = base8 + "/" + wmDetId;
    if (hasOnnxSub(lamaId)) dirs.lama = base8 + "/" + lamaId;
    if (hasReadySub(formulaId.c_str())) dirs.formulaRec = base8 + "/" + formulaId;
  }
  dirs.enhance = g->enhance;
  dirs.pdf = g->pdfOpts;
  if (!g->pdfPassword.empty()) dirs.pdf.password = wideToUtf8(g->pdfPassword);
  dirs.cleanup = g->imageCleanup;
  if (g->pdfPageCount > 0 && dirs.cleanup.isActive()) {
    dirs.cleanup.targetPdfPage = g->pdfCurrentPage;
  }
  dirs.watermarkTextFilter = g->watermarkTextFilter;
  dirs.tableAlgorithm = currentTableAlgorithm();
  dirs.ocrDevice = currentOcrDevice();
  dirs.vlm.device = currentVlmDevice();
  tr::DocConvertOptions docOpt;
  docOpt.pdf = dirs.pdf;
  docOpt.tryEditableCharts = true;
  docOpt.renderDpi = (dirs.pdf.dpi >= 72 && dirs.pdf.dpi <= 600) ? dirs.pdf.dpi : 200;
  if (!g->docLayoutBoxes.empty()) {
    docOpt.layoutOverrides = g->docLayoutBoxes;
  }
  if (g->layoutBarOpen) {
    g->layoutBarOpen = false;
    g->layoutDragging = false;
    layoutUI();
  }

  if (g->docxWorker.joinable()) g->docxWorker.join();
  g->docxCancel.store(false);
  g->docxConverting = true;
  syncControlStates();
  setInfoBar(InfoSeverity::Info,
             L"正在将整页文档还原为 Word (.docx)（解析文字、表格与图表，按 Esc 可取消）...");
  InvalidateRect(g->hwnd, nullptr, FALSE);
  HWND hwnd = g->hwnd;
  std::atomic<bool>* cancelPtr = &g->docxCancel;
  const std::wstring modelsDirW = g->modelsDir;

  g->docxWorker = std::thread([inUtf8, outUtf8, outPath, dirs, docOpt, hwnd, cancelPtr, modelsDirW]() {
    auto* res = new DocxConvertAsyncResult();
    res->outPath = outPath;
    auto progFn = [hwnd](int pct, const std::wstring& msg) {
      auto* text = new std::wstring(L"正在转 Word (" + std::to_wstring(std::clamp(pct, 0, 100)) +
                                    L"%)：" + msg);
      if (!PostMessageW(hwnd, WM_APP_DOCX_PROGRESS, 0, reinterpret_cast<LPARAM>(text))) {
        delete text;
      }
    };
    tr::ModelCatalog catalog;
    const bool haveCatalog = tr::loadModelCatalog(catalog);
    bool runtimeChecked = false;
    tr::Recognizer::ProvisionFn provision;
    if (!modelsDirW.empty()) {
      provision = [catalog, haveCatalog, modelsDirW, progFn, cancelPtr, runtimeChecked](
                      const std::string& modelDir, std::string& error) mutable -> bool {
        if (!runtimeChecked) {
          runtimeChecked = true;
          const std::wstring rtErr = tr::checkLocalRuntime(
              [&](const std::wstring& dllName) {
                progFn(5, L"正在加载本地推理引擎 (" + dllName + L")…");
              },
              cancelPtr);
          if (cancelPtr && cancelPtr->load()) return false;
          if (!rtErr.empty()) {
            error = wideToUtf8(rtErr);
            return false;
          }
        }
        const size_t slash = modelDir.find_last_of("/\\");
        const std::string id =
            slash == std::string::npos ? modelDir : modelDir.substr(slash + 1);
        if (tr::modelDirReady(modelsDirW, id)) return true;
        if (!haveCatalog) {
          error = "内置模型清单读取失败";
          return false;
        }
        std::wstring werr;
        auto dlProg = [progFn](int pct, const std::wstring& stage) {
          progFn(pct < 0 ? 5 : std::clamp(pct, 0, 100), stage);
        };
        if (!tr::ensureModels(catalog, modelsDirW, {id}, dlProg, cancelPtr, werr)) {
          error = wideToUtf8(werr);
          return false;
        }
        return true;
      };
    }
    try {
      res->stats = tr::convertDocumentToDocx(inUtf8, outUtf8, dirs, docOpt, progFn, cancelPtr,
                                             provision);
      res->ok = true;
    } catch (const tr::Cancelled&) {
      res->error = L"已取消转换";
    } catch (const std::exception& e) {
      res->error = utf8ToWide(e.what());
    } catch (...) {
      res->error = L"未知错误";
    }
    if (!PostMessageW(hwnd, WM_APP_DOCX_DONE, 0, (LPARAM)res)) delete res;
  });
}

// ---------------------------------------------------------------------------
// Recognition Worker
// ---------------------------------------------------------------------------
void startRecognition() {
  if (g->busy || g->docxConverting || g->imagePath.empty()) return;
  if (g->cellEditing) {
    g->cellEditing = false;
    g->imeCompStr.clear();
    KillTimer(g->hwnd, kCaretTimerId);
  }
  if (g->editBarOpen || g->layoutBarOpen) {
    if (g->editBarOpen && g->editTool == AppState::EditTool::Crop) applyCropMode();
    g->editBarOpen = false;
    g->layoutBarOpen = false;
    g->layoutDragging = false;
    g->editTool = AppState::EditTool::Pan;
    g->compareSplitMode = false;
    g->editCompareHolding = false;
    syncControlStates();
    layoutUI();
  }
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
  dirs.cleanup = g->imageCleanup;
  dirs.watermarkTextFilter = g->watermarkTextFilter;
  if (g->pdfPageCount > 0 && dirs.cleanup.isActive()) {
    dirs.cleanup.targetPdfPage = g->pdfCurrentPage;
  }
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
    if (tr::usesSelfPipeline(dirs.tableAlgorithm)) {
      const std::string docOriId =
          g_config.auxDocOri.empty() ? std::string("PP-LCNet_x1_0_doc_ori") : g_config.auxDocOri;
      const std::string layoutId =
          g_config.auxLayoutDet.empty() ? std::string("PP-DocLayoutV4") : g_config.auxLayoutDet;
      dirs.docOri = join(docOriId);
      dirs.layoutDet = join(layoutId);
      dirs.wiredStructure = join("SLANeXt_wired");
      dirs.wirelessStructure = join("SLANeXt_wireless");
      const std::string uvdocId = g_config.auxUvdoc.empty() ? std::string("UVDoc") : g_config.auxUvdoc;
      const std::string tlOriId = g_config.auxTextlineOri.empty()
                                      ? std::string("PP-LCNet_x1_0_textline_ori")
                                      : g_config.auxTextlineOri;
      const std::string wiredSegId = g_config.auxWiredLineSeg.empty()
                                         ? std::string("WiredLineUNet")
                                         : g_config.auxWiredLineSeg;
      const std::string srId =
          g_config.auxSuperRes.empty() ? std::string("RealESRGAN_x4v3") : g_config.auxSuperRes;
      const std::string wmDetId = g_config.auxWatermarkDet.empty()
                                      ? std::string("WatermarkDet_YOLO11")
                                      : g_config.auxWatermarkDet;
      const std::string lamaId = g_config.auxLama.empty() ? std::string("LaMa") : g_config.auxLama;
      const std::string formulaId = g_config.auxFormulaRec.empty()
                                        ? std::string("PP-FormulaNet_plus-M")
                                        : g_config.auxFormulaRec;
      dirs.uvdoc = join(uvdocId);
      dirs.textlineOri = join(tlOriId);
      dirs.wiredLineSeg = join(wiredSegId);
      dirs.superRes = join(srId);
      dirs.watermarkDet = join(wmDetId);
      dirs.lama = join(lamaId);
      dirs.formulaRec = join(formulaId);
    }
  }

  if (tencent || (!useVlm && source != L"local")) {
    // PRIV-01: strict offline mode forbids all cloud uploads!
    if (g->strictOfflineMode) {
      setInfoBar(InfoSeverity::Warning,
                 L"当前处于「严格离线模式」，已阻止向云端 OCR 上传文档。如需云端识别请先在设置中关闭严格离线模式，或切换为本地模型。");
      return;
    }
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

  std::string image8 = wideToUtf8(g->imagePath);
  std::vector<std::wstring> batchFiles = g->batchQueue;
  if (batchFiles.empty()) batchFiles.push_back(g->imagePath);

  // PRIV-01: Explicit user consent before uploading documents to any third-party cloud API
  // (covers single runs, batch queues, AND global hotkey triggers).
  if ((dirs.useTencentOcr || dirs.useCloudOcr) && g->autoExportPath.empty() && !g->autoCopyAndExit) {
    const std::string providerKey =
        (dirs.useTencentOcr ? ("tencent:" + dirs.tencentVersion) : ("baidu:" + dirs.cloudModel)) +
        "|files=" + std::to_string(batchFiles.size()) + "|pages=" + dirs.pdf.pageRange;
    if (g->cloudConsentAckKey != providerKey) {
      const std::wstring provName =
          dirs.useTencentOcr ? L"腾讯云表格识别 API" : L"百度飞桨 AI Studio 云端 OCR";
      const std::wstring scopeDesc =
          batchFiles.size() > 1
              ? (L"共 " + std::to_wstring(batchFiles.size()) + L" 个批量文件")
              : (fileNameFromPath(g->imagePath) +
                 (dirs.pdf.pageRange.empty() ? L"" : (L"（页码：" + utf8ToWide(dirs.pdf.pageRange) + L"）")));
      const std::wstring consentMsg =
          L"即将把文档图像上传至第三方云端服务：\n"
          L"· 服务提供方：" + provName + L"\n"
          L"· 上传范围：" + scopeDesc + L"\n"
          L"· 注意事项：可能消耗您的云端 API 额度，并受对应第三方隐私政策约束。涉及财务/个人敏感文档请优先使用本地离线模型。\n\n"
          L"是否同意本次上传并继续识别？";
      if (MessageBoxW(g->hwnd, consentMsg.c_str(), L"云端上传确认（隐私边界）",
                      MB_OKCANCEL | MB_ICONWARNING) != IDOK) {
        setInfoBar(InfoSeverity::Info, L"已取消云端上传；未发送任何文档数据。您可切换为「本地模型」离线识别。");
        return;
      }
      g->cloudConsentAckKey = providerKey;
    }
    g->activeDocSensitive = true;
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

  // PRIV-01 / UX-02: Strict offline mode blocks automatic network model downloads and tells user exactly what is missing.
  if (g->strictOfflineMode && (!missingModels.empty() || missingVlmUpfront)) {
    std::wstring missList;
    for (size_t mi = 0; mi < missingModels.size(); ++mi) {
      if (mi > 0) missList += L"、";
      missList += utf8ToWide(missingModels[mi]);
    }
    if (missingVlmUpfront) {
      if (!missList.empty()) missList += L"、";
      missList += L"MinerU2.5-Pro-1.2B";
    }
    setInfoBar(InfoSeverity::Error,
               L"严格离线模式下缺少本地模型：" + missList +
                   L"。请将离线模型目录复制到「" + g->modelsDir + L"」或在设置中关闭严格离线模式。");
    return;
  }

  // SAVE-01: Never destroy existing edited results before re-recognition actually succeeds!
  // Save a full backup so cancellation or failure restores the user's previous tables intact.
  g->hasPendingRetryBackup = !g->tables.empty();
  if (g->hasPendingRetryBackup) {
    if (g->activeTable >= 0 && g->activeTable < (int)g->tableMetas.size()) {
      g->tableMetas[(size_t)g->activeTable] = g->cellMeta;
    }
    g->retryBackupTables = g->tables;
    g->retryBackupMetas = g->tableMetas;
    g->retryBackupActiveTable = g->activeTable;
  } else {
    g->retryBackupTables.clear();
    g->retryBackupMetas.clear();
  }
  const uint64_t launchDocId = g->docSessionId;
  const uint64_t launchTaskGen = ++g->activeTaskGen;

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
  layoutUI();
  ensureAnimTimer();
  InvalidateRect(g->hwnd, nullptr, FALSE);
  // Remind the user immediately when the window is not in the foreground (hidden in tray,
  // minimized, or behind another app).
  g->taskbarErrorState = false;
  updateTaskbarAndTitleProgress();
  if (!isAppInForeground()) {
    std::wstring startMsg;
    if (g->showExportDialogAfterRun) {
      if (g->backgroundAction == kBgActionCopyTsv) {
        startMsg = L"正在识别剪贴板图片，完成后将自动复制到剪贴板。";
      } else if (g->backgroundAction == kBgActionSendToWps) {
        startMsg = L"正在识别剪贴板图片，完成后将自动写入 WPS。";
      } else {
        startMsg = L"正在识别剪贴板图片，完成后会弹出导出选项。";
      }
    } else {
      const size_t slash = g->imagePath.find_last_of(L"\\/");
      const std::wstring fileName =
          (slash == std::wstring::npos) ? g->imagePath : g->imagePath.substr(slash + 1);
      if (!fileName.empty()) {
        startMsg = expectDownload
                       ? (L"正在准备模型并识别「" + fileName + L"」，完成后将通知您。")
                       : (L"正在识别「" + fileName + L"」，完成后将通知您。");
      } else {
        startMsg = expectDownload ? L"正在准备模型并识别表格，完成后将通知您。"
                                  : L"正在识别表格，完成后将通知您。";
      }
    }
    showTrayBalloon(L"开始识别", startMsg);
    showStatusHud(L"正在识别表格…", startMsg, false, 0);
  }

  if (g->worker.joinable()) g->worker.join();
  const std::wstring modelsDir = g->modelsDir;
  const bool strictOffline = g->strictOfflineMode;
  g->worker = std::thread([dirs, image8, batchFiles, missingModels, modelsDir, expectDownload,
                           strictOffline, launchDocId, launchTaskGen]() {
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
      auto provision = [catalog, haveCatalog, modelsDir, dirs, downloadProgress, strictOffline](
                           const std::string& modelDir, std::string& error) -> bool {
        const size_t slash = modelDir.find_last_of("/\\");
        const std::string id =
            slash == std::string::npos ? modelDir : modelDir.substr(slash + 1);
        if (tr::isVlmModelId(catalog, id)) {
          tr::VlmOptions vlmProbe = dirs.vlm;
          std::string probeErr;
          if (tr::mineru::resolveVlmModelFiles(dirs.modelsRoot, vlmProbe, probeErr)) return true;
          if (strictOffline) {
            error = "严格离线模式下缺少 VLM 模型 (" + id + ")，已跳过联网下载";
            return false;
          }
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
        if (strictOffline) {
          error = "严格离线模式下缺少模型 (" + id + ")，已跳过联网下载";
          return false;
        }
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
        const bool wantReuse = (g->modelCachePolicy != kModelCacheReleaseNow) ||
                               (batchFiles.size() > 1);
        if (!g->cachedRec || !g->cachedDirs.sameModels(dirs)) {
          g->cachedRec = std::make_unique<tr::Recognizer>(dirs, provision, wantReuse);
          g->cachedDirs = dirs;
        } else {
          g->cachedRec->setReuseModels(wantReuse);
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
          if (g->cachedDirs.cleanup != dirs.cleanup) {
            g->cachedRec->setImageCleanup(dirs.cleanup);
            g->cachedDirs.cleanup = dirs.cleanup;
          }
          if (g->cachedDirs.watermarkTextFilter != dirs.watermarkTextFilter) {
            g->cachedRec->setWatermarkTextFilter(dirs.watermarkTextFilter);
            g->cachedDirs.watermarkTextFilter = dirs.watermarkTextFilter;
          }
        }
        g->cachedRec->setProvision(provision);
        rec = g->cachedRec.get();
      }
      std::vector<tr::TableResult> results;
      if (batchFiles.size() <= 1) {
        TR_LOG_INFO("gui", "recognize start path=%s algo=%d", image8.c_str(), (int)dirs.tableAlgorithm);
        results = rec->run(image8, recProgress, &g->cancel);
      } else {
        TR_LOG_INFO("gui", "batch recognize start files=%zu algo=%d", batchFiles.size(), (int)dirs.tableAlgorithm);
        std::string lastErr;
        for (size_t bi = 0; bi < batchFiles.size(); ++bi) {
          if (g->cancel) throw tr::Cancelled{};
          const std::wstring& bf = batchFiles[bi];
          const std::wstring fname = fileNameFromPath(bf);
          std::wstring stem = fname;
          const size_t dot = stem.find_last_of(L'.');
          if (dot != std::wstring::npos && dot > 0) stem = stem.substr(0, dot);
          const int pctLo = (int)((bi * 100) / batchFiles.size());
          const int pctHi = (int)(((bi + 1) * 100) / batchFiles.size());
          const std::wstring prefix = L"[" + std::to_wstring(bi + 1) + L"/" +
                                      std::to_wstring(batchFiles.size()) + L"] " + fname + L" · ";
          auto batchProgress = [&](int subPct, const std::wstring& stage) {
            const int mapped = pctLo + (std::clamp(subPct, 0, 100) * std::max(1, pctHi - pctLo)) / 100;
            recProgress(std::clamp(mapped, 0, 100), prefix + stage);
          };
          try {
            std::vector<tr::TableResult> one = rec->run(wideToUtf8(bf), batchProgress, &g->cancel);
            for (size_t ti = 0; ti < one.size(); ++ti) {
              if (one[ti].sheetName.empty() || one[ti].sheetName == "Sheet1") {
                one[ti].sheetName = wideToUtf8(stem) +
                                    (one.size() > 1 ? ("-" + std::to_string(ti + 1)) : "");
              }
              results.push_back(std::move(one[ti]));
            }
          } catch (const tr::Cancelled&) {
            throw;
          } catch (const std::exception& fe) {
            lastErr = fe.what();
            TR_LOG_WARN("gui", "batch file failed idx=%zu err=%s", bi, fe.what());
          }
        }
        if (results.empty()) {
          throw std::runtime_error(lastErr.empty() ? "批量识别未检测到有效表格" : lastErr);
        }
      }
      TR_LOG_INFO("gui", "recognize done tables=%zu doc=%llu gen=%llu", results.size(),
                  (unsigned long long)launchDocId, (unsigned long long)launchTaskGen);
      auto* payload = new std::vector<tr::TableResult>(std::move(results));
      // Pack task generation into WPARAM so stale late completions are safely discarded (SAVE-01).
      const WPARAM packedGen = static_cast<WPARAM>(launchTaskGen);
      if (!PostMessageW(g->hwnd, WM_APP_DONE, packedGen, (LPARAM)payload)) delete payload;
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

void cancelDocxConversion() {
  if (!g || !g->docxConverting || g->docxCancel.load()) return;
  g->docxCancel.store(true);
  setInfoBar(InfoSeverity::Info, L"正在取消转 Word 任务，请稍候…");
  InvalidateRect(g->hwnd, nullptr, FALSE);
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

  paintAppIconBadge(D2D1::RectF(52.0f, midY - 11.0f, 74.0f, midY + 11.0f));

  const D2D1_COLOR_F titleCol = g->windowActive ? g->theme.textPrimary : g->theme.textTertiary;
  drawText(L"表格识别工具", g->fmtTitle, D2D1::RectF(84.0f, bar.top, 202.0f, bar.bottom), titleCol);

  if (!g->imagePath.empty()) {
    std::wstring fname = fileNameFromPath(g->imagePath);
    float leftEdgeOfIcons = g->layout.capMin.left - 196.0f;
    if (Ctrl* ab = findCtrl(kCtrlAbout)) leftEdgeOfIcons = ab->rect.left - 12.0f;
    else if (Ctrl* sc = findCtrl(kCtrlSettings)) leftEdgeOfIcons = sc->rect.left - 12.0f;
    if (leftEdgeOfIcons > 246.0f) {
      float measured = textWidth(fname, g->fmtCaption);
      float pillW = std::min(leftEdgeOfIcons - 204.0f, std::max(56.0f, measured + 22.0f));
      D2D1_RECT_F pill = D2D1::RectF(204.0f, midY - 11.0f, 204.0f + pillW, midY + 11.0f);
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
  const D2D1_RECT_F& vp = g->layout.modelCardViewport;
  if (mc.right <= mc.left || mc.bottom <= mc.top) return;
  fillRound(mc, kRadiusCard, g->theme.cardFill);
  strokeRound(mc, kRadiusCard, 1.0f, g->theme.cardStroke);
  const float hdrH = 42.0f;
  drawText(L"快捷设置", g->fmtSection,
           D2D1::RectF(mc.left + 14.0f, mc.top, mc.right - 14.0f, mc.top + hdrH),
           g->theme.textPrimary);
  setBrush(g->theme.divider);
  g->dc->DrawLine(D2D1::Point2F(mc.left + 1.0f, mc.top + hdrH),
                  D2D1::Point2F(mc.right - 1.0f, mc.top + hdrH), g->brush, 1.0f);
  if (vp.bottom > vp.top) {
    g->dc->PushAxisAlignedClip(vp, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    if (g->layout.quickModeHint.bottom > vp.top && g->layout.quickModeHint.top < vp.bottom) {
      if (Ctrl* qm = findCtrl(kCtrlComboQuickMode)) {
        drawText(quickModeHintText(qm->sel), g->fmtCaption, g->layout.quickModeHint,
                 g->theme.textTertiary);
      }
    }
    if (g->advancedExpanded) {
      if (g->layout.modelOptionsDividerY > vp.top && g->layout.modelOptionsDividerY < vp.bottom) {
        setBrush(g->theme.divider);
        g->dc->DrawLine(D2D1::Point2F(mc.left + 12.0f, g->layout.modelOptionsDividerY),
                        D2D1::Point2F(mc.right - 12.0f, g->layout.modelOptionsDividerY), g->brush,
                        1.0f);
      }
      if (g->layout.enhanceHeader.bottom > vp.top && g->layout.enhanceHeader.top < vp.bottom) {
        drawText(L"图像增强", g->fmtCaption, g->layout.enhanceHeader,
                 sourceIsTencent() ? g->theme.textDisabled : g->theme.textSecondary);
      }
    }
    g->dc->PopAxisAlignedClip();
  }
}

void paintInfoBar() {
  if (!g->infoBar.visible()) return;
  const D2D1_RECT_F& r = g->layout.infoBar;
  D2D1_COLOR_F bg = g->theme.infoBg, acc = g->theme.infoAccent;
  switch (g->infoBar.severity) {
    case InfoSeverity::Warning:
      bg = g->theme.warnBg;
      acc = g->theme.warnAccent;
      break;
    case InfoSeverity::Success:
      bg = g->theme.successBg;
      acc = g->theme.successAccent;
      break;
    case InfoSeverity::Error:
      bg = g->theme.errorBg;
      acc = g->theme.errorAccent;
      break;
    default:
      break;
  }

  fillRound(r, kRadiusInfoBar, bg);
  strokeRound(r, kRadiusInfoBar, 1.0f, g->theme.cardStroke);

  const float cy = (r.top + r.bottom) * 0.5f;
  const float cx = r.left + 20.0f;
  setBrush(acc);
  g->dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), 8.5f, 8.5f), g->brush);
  const D2D1_COLOR_F glyphCol = (g->dark && g->infoBar.severity != InfoSeverity::Error)
                                    ? rgba(20, 20, 20)
                                    : rgba(255, 255, 255);
  setBrush(glyphCol);
  switch (g->infoBar.severity) {
    case InfoSeverity::Success:
      g->dc->DrawLine(D2D1::Point2F(cx - 3.4f, cy + 0.2f), D2D1::Point2F(cx - 1.0f, cy + 2.7f),
                      g->brush, 1.5f, g->roundStroke);
      g->dc->DrawLine(D2D1::Point2F(cx - 1.0f, cy + 2.7f), D2D1::Point2F(cx + 3.6f, cy - 2.6f),
                      g->brush, 1.5f, g->roundStroke);
      break;
    case InfoSeverity::Error:
      g->dc->DrawLine(D2D1::Point2F(cx - 2.9f, cy - 2.9f), D2D1::Point2F(cx + 2.9f, cy + 2.9f),
                      g->brush, 1.5f, g->roundStroke);
      g->dc->DrawLine(D2D1::Point2F(cx + 2.9f, cy - 2.9f), D2D1::Point2F(cx - 2.9f, cy + 2.9f),
                      g->brush, 1.5f, g->roundStroke);
      break;
    case InfoSeverity::Warning:
      g->dc->DrawLine(D2D1::Point2F(cx, cy - 3.6f), D2D1::Point2F(cx, cy + 0.6f), g->brush, 1.6f,
                      g->roundStroke);
      g->dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy + 3.2f), 1.0f, 1.0f), g->brush);
      break;
    default:
      g->dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy - 3.2f), 1.0f, 1.0f), g->brush);
      g->dc->DrawLine(D2D1::Point2F(cx, cy - 0.6f), D2D1::Point2F(cx, cy + 3.6f), g->brush, 1.55f,
                      g->roundStroke);
      break;
  }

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

bool isTallLongScreenshot(D2D1_SIZE_F sz, const D2D1_RECT_F& stage) {
  if (sz.width <= 0.0f || sz.height <= 0.0f) return false;
  const float pad = 14.0f;
  const float availW = std::max(1.0f, (stage.right - stage.left) - 2.0f * pad);
  const float availH = std::max(1.0f, (stage.bottom - stage.top) - 2.0f * pad);
  const float fitW = availW / sz.width;
  const float fitH = availH / sz.height;
  return (sz.height > sz.width * 1.85f) && (fitH < fitW * 0.65f);
}

bool isUltraWideScreenshot(D2D1_SIZE_F sz, const D2D1_RECT_F& stage) {
  if (sz.width <= 0.0f || sz.height <= 0.0f) return false;
  const float pad = 14.0f;
  const float availW = std::max(1.0f, (stage.right - stage.left) - 2.0f * pad);
  const float availH = std::max(1.0f, (stage.bottom - stage.top) - 2.0f * pad);
  const float fitW = availW / sz.width;
  const float fitH = availH / sz.height;
  return (sz.width > sz.height * 2.8f) && (fitW < fitH * 0.55f);
}

float computePreviewFitScale(const D2D1_RECT_F& canvas) {
  D2D1_SIZE_F sz = previewLogicalSize();
  if (sz.width <= 0.0f || sz.height <= 0.0f) return 1.0f;
  const D2D1_RECT_F stage = previewStageRect(canvas);
  const float pad = 14.0f;
  float availW = std::max(1.0f, (stage.right - stage.left) - 2.0f * pad);
  float availH = std::max(1.0f, (stage.bottom - stage.top) - 2.0f * pad);
  // Super-long vertical screenshot: fit to width (leaving room for the vertical scrollbar) so
  // text & table rows are immediately readable instead of shrinking into a thin strip.
  if (isTallLongScreenshot(sz, stage)) {
    const float sbAvailW = std::max(1.0f, availW - 14.0f);
    return std::min(sbAvailW / sz.width, 1.0f);
  }
  // Ultra-wide horizontal screenshot: fit to height so rows stay readable, scrollable horizontally.
  if (isUltraWideScreenshot(sz, stage)) {
    return std::min(availH / sz.height, 1.0f);
  }
  float rawFit = std::min(availW / sz.width, availH / sz.height);
  // Optimal initial display: fit large images completely; for small screenshots, avoid blurry
  // over-enlargement by keeping crisp 100% when already filling >=55% of either axis, or <=1.35x.
  if (rawFit > 1.0f) {
    if (sz.width >= availW * 0.55f || sz.height >= availH * 0.55f) return 1.0f;
    return std::min(rawFit, 1.35f);
  }
  return rawFit;
}

float currentPreviewScale(const D2D1_RECT_F& canvas) {
  return g->previewFitMode ? computePreviewFitScale(canvas) : g->previewZoom;
}

D2D1_RECT_F previewImageDestRect() {
  D2D1_SIZE_F sz = previewLogicalSize();
  if (sz.width <= 0.0f || sz.height <= 0.0f) return D2D1::RectF(0, 0, 0, 0);
  const D2D1_RECT_F& canvas = g->layout.previewCanvas;
  const D2D1_RECT_F stage = previewStageRect(canvas);
  const float scale = currentPreviewScale(canvas);
  const float dw = sz.width * scale;
  const float dh = sz.height * scale;
  const float cx = (stage.left + stage.right) * 0.5f + g->previewPanX;
  const float cy = (stage.top + stage.bottom) * 0.5f + g->previewPanY;
  return D2D1::RectF(cx - dw * 0.5f, cy - dh * 0.5f, cx + dw * 0.5f, cy + dh * 0.5f);
}

bool dipToPreviewNorm(D2D1_POINT_2F dp, float* nx, float* ny, bool clampToImage = false) {
  const D2D1_RECT_F dst = previewImageDestRect();
  const float dw = dst.right - dst.left;
  const float dh = dst.bottom - dst.top;
  if (dw <= 1.0f || dh <= 1.0f) return false;
  const float rx = (dp.x - dst.left) / dw;
  const float ry = (dp.y - dst.top) / dh;
  if (!clampToImage && (rx < 0.0f || rx > 1.0f || ry < 0.0f || ry > 1.0f)) return false;
  float ux = std::clamp(rx, 0.0f, 1.0f);
  float uy = std::clamp(ry, 0.0f, 1.0f);
  if (previewCropApplied()) {
    ux = g->imageCleanup.cropX0 + ux * (g->imageCleanup.cropX1 - g->imageCleanup.cropX0);
    uy = g->imageCleanup.cropY0 + uy * (g->imageCleanup.cropY1 - g->imageCleanup.cropY0);
  }
  if (nx) *nx = ux;
  if (ny) *ny = uy;
  return true;
}

AppState::CropDragMode hitCropHandle(D2D1_POINT_2F dp) {
  if (!g->imageCleanup.hasValidCrop()) return AppState::CropDragMode::NewBox;
  const D2D1_RECT_F dst = previewImageDestRect();
  const float dw = dst.right - dst.left;
  const float dh = dst.bottom - dst.top;
  if (dw <= 4.0f || dh <= 4.0f) return AppState::CropDragMode::NewBox;
  const float x0 = dst.left + g->imageCleanup.cropX0 * dw;
  const float y0 = dst.top + g->imageCleanup.cropY0 * dh;
  const float x1 = dst.left + g->imageCleanup.cropX1 * dw;
  const float y1 = dst.top + g->imageCleanup.cropY1 * dh;
  const float tol = 9.0f;
  const bool nearL = std::fabs(dp.x - x0) <= tol && dp.y >= y0 - tol && dp.y <= y1 + tol;
  const bool nearR = std::fabs(dp.x - x1) <= tol && dp.y >= y0 - tol && dp.y <= y1 + tol;
  const bool nearT = std::fabs(dp.y - y0) <= tol && dp.x >= x0 - tol && dp.x <= x1 + tol;
  const bool nearB = std::fabs(dp.y - y1) <= tol && dp.x >= x0 - tol && dp.x <= x1 + tol;
  if (nearL && nearT) return AppState::CropDragMode::TL;
  if (nearR && nearT) return AppState::CropDragMode::TR;
  if (nearL && nearB) return AppState::CropDragMode::BL;
  if (nearR && nearB) return AppState::CropDragMode::BR;
  if (nearL) return AppState::CropDragMode::Left;
  if (nearR) return AppState::CropDragMode::Right;
  if (nearT) return AppState::CropDragMode::Top;
  if (nearB) return AppState::CropDragMode::Bottom;
  if (dp.x > x0 && dp.x < x1 && dp.y > y0 && dp.y < y1) return AppState::CropDragMode::Move;
  return AppState::CropDragMode::NewBox;
}

int hitLayoutBoxHandle(D2D1_POINT_2F dp, AppState::CropDragMode* outMode) {
  if (outMode) *outMode = AppState::CropDragMode::NewBox;
  if (!g || g->docLayoutBoxes.empty()) return -1;
  const D2D1_RECT_F dst = previewImageDestRect();
  const float dw = dst.right - dst.left;
  const float dh = dst.bottom - dst.top;
  if (dw <= 4.0f || dh <= 4.0f) return -1;
  const int curPg = currentLayoutPageIndex();
  const float tol = 8.0f;

  auto testHandles = [&](const tr::DocLayoutBox& b) -> AppState::CropDragMode {
    const float x0 = dst.left + (float)b.x0 * dw;
    const float y0 = dst.top + (float)b.y0 * dh;
    const float x1 = dst.left + (float)b.x1 * dw;
    const float y1 = dst.top + (float)b.y1 * dh;
    const bool nearL = std::fabs(dp.x - x0) <= tol && dp.y >= y0 - tol && dp.y <= y1 + tol;
    const bool nearR = std::fabs(dp.x - x1) <= tol && dp.y >= y0 - tol && dp.y <= y1 + tol;
    const bool nearT = std::fabs(dp.y - y0) <= tol && dp.x >= x0 - tol && dp.x <= x1 + tol;
    const bool nearB = std::fabs(dp.y - y1) <= tol && dp.x >= x0 - tol && dp.x <= x1 + tol;
    if (nearL && nearT) return AppState::CropDragMode::TL;
    if (nearR && nearT) return AppState::CropDragMode::TR;
    if (nearL && nearB) return AppState::CropDragMode::BL;
    if (nearR && nearB) return AppState::CropDragMode::BR;
    if (nearL) return AppState::CropDragMode::Left;
    if (nearR) return AppState::CropDragMode::Right;
    if (nearT) return AppState::CropDragMode::Top;
    if (nearB) return AppState::CropDragMode::Bottom;
    if (dp.x > x0 && dp.x < x1 && dp.y > y0 && dp.y < y1) return AppState::CropDragMode::Move;
    return AppState::CropDragMode::None;
  };

  if (g->selectedLayoutBox >= 0 && g->selectedLayoutBox < (int)g->docLayoutBoxes.size() &&
      g->docLayoutBoxes[(size_t)g->selectedLayoutBox].pageIndex == curPg) {
    const AppState::CropDragMode m = testHandles(g->docLayoutBoxes[(size_t)g->selectedLayoutBox]);
    if (m != AppState::CropDragMode::None) {
      if (outMode) *outMode = m;
      return g->selectedLayoutBox;
    }
  }
  for (int i = (int)g->docLayoutBoxes.size() - 1; i >= 0; --i) {
    if (g->docLayoutBoxes[(size_t)i].pageIndex != curPg) continue;
    const AppState::CropDragMode m = testHandles(g->docLayoutBoxes[(size_t)i]);
    if (m != AppState::CropDragMode::None) {
      if (outMode) *outMode = m;
      return i;
    }
  }
  return -1;
}

void clampPreviewPan() {
  D2D1_SIZE_F sz = previewLogicalSize();
  if (sz.width <= 0.0f || sz.height <= 0.0f) {
    g->previewPanX = g->previewPanY = 0.0f;
    return;
  }
  const D2D1_RECT_F& canvas = g->layout.previewCanvas;
  const D2D1_RECT_F stage = previewStageRect(canvas);
  float stageW = std::max(1.0f, stage.right - stage.left);
  float stageH = std::max(1.0f, stage.bottom - stage.top);
  float scale = currentPreviewScale(canvas);
  float dw = sz.width * scale;
  float dh = sz.height * scale;
  if (dw <= stageW) {
    g->previewPanX = 0.0f;
  } else {
    float maxPanX = (dw - stageW) * 0.5f + 14.0f;
    g->previewPanX = std::clamp(g->previewPanX, -maxPanX, maxPanX);
  }
  if (dh <= stageH) {
    g->previewPanY = 0.0f;
  } else {
    float maxPanY = (dh - stageH) * 0.5f + 14.0f;
    g->previewPanY = std::clamp(g->previewPanY, -maxPanY, maxPanY);
  }
}

void resetPreviewViewForCurrentImage() {
  g->previewFitMode = true;
  g->previewZoom = 1.0f;
  g->previewPanX = 0.0f;
  g->previewPanY = 0.0f;
  D2D1_SIZE_F sz = previewLogicalSize();
  if (sz.width <= 0.0f || sz.height <= 0.0f) return;
  const D2D1_RECT_F& canvas = g->layout.previewCanvas;
  const D2D1_RECT_F stage = previewStageRect(canvas);
  const float stageW = std::max(1.0f, stage.right - stage.left);
  const float stageH = std::max(1.0f, stage.bottom - stage.top);
  const float scale = computePreviewFitScale(canvas);
  const float dw = sz.width * scale;
  const float dh = sz.height * scale;
  if (dh > stageH + 4.0f) {
    // Anchor long vertical screenshots at the TOP so the header row is immediately visible.
    g->previewPanY = (dh - stageH) * 0.5f + 12.0f;
  }
  if (dw > stageW + 4.0f) {
    // Anchor ultra-wide screenshots at the LEFT edge.
    g->previewPanX = (dw - stageW) * 0.5f + 12.0f;
  }
  clampPreviewPan();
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
  ID2D1Bitmap* activeBmp = activePreviewBitmap();

  fillRound(card, kRadiusCard, g->theme.cardFill);
  strokeRound(card, kRadiusCard, 1.0f, g->theme.cardStroke);

  const float effectiveScale = activeBmp ? currentPreviewScale(canvas) : 1.0f;
  const int zoomPct = std::max(1, (int)std::lround(effectiveScale * 100.0f));

  const wchar_t* hdrTitle = g->editBarOpen
                                ? L"图像清理"
                                : (g->layoutBarOpen
                                       ? L"版面校对"
                                       : (g->pdfPageCount > 0 ? L"PDF 预览" : L"图片预览"));
  drawText(hdrTitle, g->fmtSection,
           D2D1::RectF(hdr.left + 14.0f, hdr.top, hdr.left + 86.0f, hdr.bottom),
           g->theme.textPrimary);
  if (g->imgPixelW > 0 && g->imgPixelH > 0) {
    float metaRight = hdr.right - 14.0f;
    if (Ctrl* editBtn = findCtrl(kCtrlEditToggle); editBtn && editBtn->visible) {
      metaRight = std::min(metaRight, editBtn->rect.left - 8.0f);
    }
    if (Ctrl* layBtn = findCtrl(kCtrlLayoutToggle); layBtn && layBtn->visible) {
      metaRight = std::min(metaRight, layBtn->rect.left - 8.0f);
    }
    if (Ctrl* docBtn = findCtrl(kCtrlConvertDocx); docBtn && docBtn->visible) {
      metaRight = std::min(metaRight, docBtn->rect.left - 8.0f);
    }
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

  // Contextual interactive image cleanup toolbar docked beneath previewHeader / previewPdfBar.
  if (g->layout.previewEditBar.bottom > g->layout.previewEditBar.top) {
    const D2D1_RECT_F& eb = g->layout.previewEditBar;
    setBrush(g->theme.cardFillSecondary);
    g->dc->FillRectangle(eb, g->brush);
    if (g->layout.previewEditModeTrack.right > g->layout.previewEditModeTrack.left) {
      fillRound(g->layout.previewEditModeTrack, kRadiusCtrl, g->theme.segTrackFill);
      strokeRound(g->layout.previewEditModeTrack, kRadiusCtrl, 1.0f, g->theme.cardStroke);
    }
    const float divMidY =
        (g->layout.previewEditModeTrack.top + g->layout.previewEditModeTrack.bottom) * 0.5f;
    if (g->layout.previewEditDiv1X > eb.left) {
      setBrush(g->theme.divider);
      g->dc->DrawLine(D2D1::Point2F(g->layout.previewEditDiv1X, divMidY - 9.0f),
                      D2D1::Point2F(g->layout.previewEditDiv1X, divMidY + 9.0f), g->brush, 1.0f);
    }
    if (g->layout.previewEditDiv2X > eb.left) {
      setBrush(g->theme.divider);
      g->dc->DrawLine(D2D1::Point2F(g->layout.previewEditDiv2X, divMidY - 9.0f),
                      D2D1::Point2F(g->layout.previewEditDiv2X, divMidY + 9.0f), g->brush, 1.0f);
    }
    const bool inPickWm = (g->editTool == AppState::EditTool::PickWatermark);
    if (g->layout.previewEditTolLabel.right > g->layout.previewEditTolLabel.left) {
      drawText(inPickWm ? L"容差" : L"笔刷", g->fmtCaption, g->layout.previewEditTolLabel,
               g->theme.textSecondary);
    }
    // Continuous Fluent Slider for brush radius (Smart/Erase) or watermark strength (PickWatermark).
    if (g->layout.previewEditSlider.right > g->layout.previewEditSlider.left) {
      const D2D1_RECT_F& sr = g->layout.previewEditSlider;
      const float cy = (sr.top + sr.bottom) * 0.5f;
      const float pad = 7.0f;
      const float trackL = sr.left + pad;
      const float trackR = std::max(trackL + 1.0f, sr.right - pad);
      const float frac =
          inPickWm
              ? std::clamp((g->imageCleanup.tolerance - 10.0f) / (80.0f - 10.0f), 0.0f, 1.0f)
              : std::clamp((g->editBrushRadiusNorm - 0.008f) / (0.072f - 0.008f), 0.0f, 1.0f);
      const float thumbX = trackL + frac * (trackR - trackL);
      fillRound(D2D1::RectF(trackL, cy - 2.0f, trackR, cy + 2.0f), 2.0f,
                g->dark ? rgba(255, 255, 255, 0.16f) : rgba(0, 0, 0, 0.14f));
      fillRound(D2D1::RectF(trackL, cy - 2.0f, thumbX, cy + 2.0f), 2.0f, g->theme.accent);
      const float outerR = (g->editSliderDragging || g->editSliderHot) ? 7.0f : 6.0f;
      setBrush(g->dark ? rgba(44, 44, 48, 1.0f) : rgba(255, 255, 255, 1.0f));
      g->dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(thumbX, cy), outerR, outerR), g->brush);
      setBrush(g->theme.accent);
      g->dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(thumbX, cy), outerR, outerR), g->brush, 1.8f);
      g->dc->FillEllipse(
          D2D1::Ellipse(D2D1::Point2F(thumbX, cy), g->editSliderDragging ? 3.2f : 2.6f,
                        g->editSliderDragging ? 3.2f : 2.6f),
          g->brush);
    }
    if (g->layout.previewEditBrushBadge.right > g->layout.previewEditBrushBadge.left) {
      fillRound(g->layout.previewEditBrushBadge, 4.0f, g->theme.ctrlFill);
      strokeRound(g->layout.previewEditBrushBadge, 4.0f, 1.0f, g->theme.cardStroke);
      const int badgeVal = inPickWm ? (int)std::lround(g->imageCleanup.tolerance)
                                    : (int)std::lround(g->editBrushRadiusNorm * 1000.0f);
      drawText(std::to_wstring(badgeVal), g->fmtMicro, g->layout.previewEditBrushBadge,
               g->theme.textSecondary);
    }
    if (g->layout.previewEditHint.right > g->layout.previewEditHint.left) {
      std::wstring hint;
      if (g->editTool == AppState::EditTool::SmartBrush) hint = L"左键涂抹消除 · 右键恢复";
      else if (g->editTool == AppState::EditTool::PickWatermark) hint = L"点选水印按RGB连续去除 · 滑块调容差 · 右键恢复";
      else if (g->editTool == AppState::EditTool::EraseBrush) hint = L"左键擦除 · 右键恢复原图";
      else if (g->editTool == AppState::EditTool::Crop) hint = L"拖拽边角调整 · Enter 应用";
      drawText(hint, g->fmtCaption, g->layout.previewEditHint, g->theme.textTertiary);
    }
    setBrush(g->theme.divider);
    g->dc->DrawLine(D2D1::Point2F(card.left + 1.0f, eb.bottom),
                    D2D1::Point2F(card.right - 1.0f, eb.bottom), g->brush, 1.0f);
  }

  // Contextual interactive visual layout proofreading toolbar (P3)
  if (g->layout.previewLayoutBar.bottom > g->layout.previewLayoutBar.top) {
    const D2D1_RECT_F& lb = g->layout.previewLayoutBar;
    setBrush(g->theme.cardFillSecondary);
    g->dc->FillRectangle(lb, g->brush);
    if (g->layout.previewLayoutHint.right > g->layout.previewLayoutHint.left) {
      drawText(L"空白拖拽新建框 · 拖动边角缩放 · 右键切换类别 · Del 删除", g->fmtCaption,
               g->layout.previewLayoutHint, g->theme.textTertiary);
    }
    setBrush(g->theme.divider);
    g->dc->DrawLine(D2D1::Point2F(card.left + 1.0f, lb.bottom),
                    D2D1::Point2F(card.right - 1.0f, lb.bottom), g->brush, 1.0f);
  }

  if (Ctrl* fitBtn = findCtrl(kCtrlZoomFit)) {
    fitBtn->label = L"适应";
    fitBtn->checked = activeBmp && g->previewFitMode;
  }
  if (Ctrl* btn100 = findCtrl(kCtrlZoom100)) {
    const int pvPct = std::max(1, (int)std::lround(effectiveScale * 100.0f));
    btn100->label = std::to_wstring(pvPct) + L"%";
    btn100->checked = activeBmp && g->previewZoomExpanded && !g->previewFitMode &&
                      std::fabs(effectiveScale - 1.0f) < 0.02f;
  }

  g->dc->PushAxisAlignedClip(canvas, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
  g->previewVThumbRect = D2D1::RectF(0, 0, 0, 0);
  if (activeBmp) {
    // Subtle recessed viewer stage so light-background table screenshots stand out crisply.
    setBrush(g->dark ? rgba(12, 12, 14, 0.55f) : rgba(229, 234, 241, 0.55f));
    g->dc->FillRectangle(canvas, g->brush);

    clampPreviewPan();
    const D2D1_RECT_F dst = previewImageDestRect();
    const float dw = dst.right - dst.left;
    const float dh = dst.bottom - dst.top;

    // Soft elevation shadow + hairline frame around the image.
    fillRound(D2D1::RectF(dst.left - 3.0f, dst.top - 1.0f, dst.right + 3.0f, dst.bottom + 6.0f),
              4.0f, rgba(0, 0, 0, g->dark ? 0.28f : 0.06f));
    fillRound(D2D1::RectF(dst.left - 1.0f, dst.top - 1.0f, dst.right + 1.0f, dst.bottom + 2.0f),
              2.0f, rgba(0, 0, 0, g->dark ? 0.42f : 0.12f));

    // Use LINEAR rather than HIGH_QUALITY_CUBIC: Direct2D's multi-pass bicubic shader triggers
    // VRAM corruption / TDR on some integrated and hybrid GPU drivers with DirectComposition.
    D2D1_INTERPOLATION_MODE interp = (effectiveScale >= 4.0f)
                                         ? D2D1_INTERPOLATION_MODE_NEAREST_NEIGHBOR
                                         : D2D1_INTERPOLATION_MODE_LINEAR;
    const bool showSplit = g->compareSplitMode && !g->editCompareHolding &&
                           g->editTool != AppState::EditTool::Crop &&
                           g->imageCleanup.isActive() && g->previewEditedBmp &&
                           g->previewOrigWorkBmp;
    if (showSplit) {
      const D2D1_RECT_F visStage = previewStageRect(canvas);
      const float visTop = std::max(dst.top, visStage.top);
      const float visBot = std::min(dst.bottom, visStage.bottom);
      const float visLeft = std::max(dst.left, visStage.left);
      const float visRight = std::min(dst.right, visStage.right);
      const float splitX = dst.left + std::clamp(g->compareSplitX, 0.05f, 0.95f) * dw;
      // Left half: original uncleaned reference
      g->dc->PushAxisAlignedClip(D2D1::RectF(dst.left, dst.top, splitX, dst.bottom),
                                 D2D1_ANTIALIAS_MODE_ALIASED);
      g->dc->DrawBitmap(g->previewOrigWorkBmp, dst, 1.0f, interp, nullptr, nullptr);
      g->dc->PopAxisAlignedClip();
      // Right half: cleaned result
      g->dc->PushAxisAlignedClip(D2D1::RectF(splitX, dst.top, dst.right, dst.bottom),
                                 D2D1_ANTIALIAS_MODE_ALIASED);
      g->dc->DrawBitmap(g->previewEditedBmp, dst, 1.0f, interp, nullptr, nullptr);
      g->dc->PopAxisAlignedClip();
      // Vertical divider + draggable circular handle + viewport-pinned labels
      setBrush(rgba(0, 0, 0, 0.28f));
      g->dc->DrawLine(D2D1::Point2F(splitX, visTop), D2D1::Point2F(splitX, visBot), g->brush,
                      4.0f);
      setBrush(rgba(255, 255, 255, 0.96f));
      g->dc->DrawLine(D2D1::Point2F(splitX, visTop), D2D1::Point2F(splitX, visBot), g->brush,
                      2.0f);
      if (visBot - visTop >= 36.0f) {
        const float hy = (visTop + visBot) * 0.5f;
        setBrush(rgba(0, 0, 0, 0.25f));
        g->dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(splitX, hy + 1.5f), 14.0f, 14.0f), g->brush);
        setBrush(g->theme.accent);
        g->dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(splitX, hy), 13.0f, 13.0f), g->brush);
        setBrush(rgba(255, 255, 255, 0.96f));
        g->dc->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(splitX, hy), 13.0f, 13.0f), g->brush, 1.6f);
        // Crisp vector left/right chevrons inside handle (sharp at every DPI).
        g->dc->DrawLine(D2D1::Point2F(splitX - 2.6f, hy - 3.6f),
                        D2D1::Point2F(splitX - 6.2f, hy), g->brush, 1.6f, g->roundStroke);
        g->dc->DrawLine(D2D1::Point2F(splitX - 6.2f, hy),
                        D2D1::Point2F(splitX - 2.6f, hy + 3.6f), g->brush, 1.6f, g->roundStroke);
        g->dc->DrawLine(D2D1::Point2F(splitX + 2.6f, hy - 3.6f),
                        D2D1::Point2F(splitX + 6.2f, hy), g->brush, 1.6f, g->roundStroke);
        g->dc->DrawLine(D2D1::Point2F(splitX + 6.2f, hy),
                        D2D1::Point2F(splitX + 2.6f, hy + 3.6f), g->brush, 1.6f, g->roundStroke);
      }
      const float badgeY = visTop + 10.0f;
      if (splitX - visLeft >= 54.0f) {
        D2D1_RECT_F lb = D2D1::RectF(splitX - 50.0f, badgeY, splitX - 8.0f, badgeY + 22.0f);
        fillRound(lb, 11.0f, rgba(0, 0, 0, 0.62f));
        drawText(L"原图", g->fmtMicro, lb, rgba(255, 255, 255, 0.96f));
      }
      if (visRight - splitX >= 62.0f) {
        D2D1_RECT_F rb = D2D1::RectF(splitX + 8.0f, badgeY, splitX + 58.0f, badgeY + 22.0f);
        fillRound(rb, 11.0f, rgba(0, 0, 0, 0.62f));
        drawText(L"清理后", g->fmtMicro, rb, rgba(255, 255, 255, 0.96f));
      }
    } else {
      g->dc->DrawBitmap(activeBmp, dst, 1.0f, interp, nullptr, nullptr);
    }

    setBrush(g->dark ? rgba(255, 255, 255, 0.12f) : rgba(0, 0, 0, 0.10f));
    g->dc->DrawRectangle(D2D1::RectF(dst.left - 0.5f, dst.top - 0.5f, dst.right + 0.5f, dst.bottom + 0.5f),
                         g->brush, 1.0f);

    // Interactive cleanup overlays (live in-progress stroke, crop box, brush cursor ring).
    const bool showOverlays = g->editBarOpen && !g->editCompareHolding;
    if (showOverlays && dw > 4.0f && dh > 4.0f) {
      const float minDimDip = std::min(dw, dh);
      auto normToDip = [&](float nx, float ny) -> D2D1_POINT_2F {
        float rx = nx, ry = ny;
        if (previewCropApplied()) {
          const float cw = std::max(1e-4f, g->imageCleanup.cropX1 - g->imageCleanup.cropX0);
          const float ch = std::max(1e-4f, g->imageCleanup.cropY1 - g->imageCleanup.cropY0);
          rx = (nx - g->imageCleanup.cropX0) / cw;
          ry = (ny - g->imageCleanup.cropY0) / ch;
        }
        return D2D1::Point2F(dst.left + rx * dw, dst.top + ry * dh);
      };
      // 1) Active in-progress brush stroke feedback (smooth translucent glow while painting).
      if (g->editingStroke && !g->imageCleanup.strokes.empty()) {
        const auto& st = g->imageCleanup.strokes.back();
        if (!st.pts.empty()) {
          const float rad = std::max(3.0f, st.radiusNorm * minDimDip);
          D2D1_COLOR_F stCol = rgba(0, 120, 215, 0.36f);  // SmartBrush: cool blue magic highlight
          if (st.kind == tr::CleanupStrokeKind::PickWatermark) stCol = rgba(138, 76, 242, 0.38f);
          else if (st.kind == tr::CleanupStrokeKind::Erase) stCol = rgba(255, 255, 255, 0.72f);
          else if (st.kind == tr::CleanupStrokeKind::Protect) stCol = rgba(28, 175, 90, 0.38f);
          setBrush(stCol);
          if (st.pts.size() == 1) {
            g->dc->FillEllipse(D2D1::Ellipse(normToDip(st.pts[0].x, st.pts[0].y), rad, rad),
                               g->brush);
          } else {
            for (size_t k = 1; k < st.pts.size(); ++k) {
              g->dc->DrawLine(normToDip(st.pts[k - 1].x, st.pts[k - 1].y),
                              normToDip(st.pts[k].x, st.pts[k].y), g->brush, rad * 2.0f,
                              g->roundStroke);
            }
          }
        }
      }

      // 2) Crop mode overlay: dark scrim + rule-of-thirds grid + 8 crisp corner/edge handles.
      if (g->editTool == AppState::EditTool::Crop && g->imageCleanup.hasCrop) {
        const float cx0 = dst.left + std::clamp(g->imageCleanup.cropX0, 0.0f, 1.0f) * dw;
        const float cy0 = dst.top + std::clamp(g->imageCleanup.cropY0, 0.0f, 1.0f) * dh;
        const float cx1 = dst.left + std::clamp(g->imageCleanup.cropX1, 0.0f, 1.0f) * dw;
        const float cy1 = dst.top + std::clamp(g->imageCleanup.cropY1, 0.0f, 1.0f) * dh;
        const D2D1_RECT_F cropR = D2D1::RectF(cx0, cy0, cx1, cy1);
        setBrush(rgba(0, 0, 0, 0.50f));
        g->dc->FillRectangle(D2D1::RectF(dst.left, dst.top, dst.right, cy0), g->brush);
        g->dc->FillRectangle(D2D1::RectF(dst.left, cy1, dst.right, dst.bottom), g->brush);
        g->dc->FillRectangle(D2D1::RectF(dst.left, cy0, cx0, cy1), g->brush);
        g->dc->FillRectangle(D2D1::RectF(cx1, cy0, dst.right, cy1), g->brush);
        // Rule-of-thirds subtle guides
        const float cw = cx1 - cx0, ch = cy1 - cy0;
        if (cw > 36.0f && ch > 36.0f) {
          setBrush(rgba(255, 255, 255, 0.35f));
          g->dc->DrawLine(D2D1::Point2F(cx0 + cw / 3.0f, cy0), D2D1::Point2F(cx0 + cw / 3.0f, cy1), g->brush, 0.8f);
          g->dc->DrawLine(D2D1::Point2F(cx0 + cw * 2.0f / 3.0f, cy0), D2D1::Point2F(cx0 + cw * 2.0f / 3.0f, cy1), g->brush, 0.8f);
          g->dc->DrawLine(D2D1::Point2F(cx0, cy0 + ch / 3.0f), D2D1::Point2F(cx1, cy0 + ch / 3.0f), g->brush, 0.8f);
          g->dc->DrawLine(D2D1::Point2F(cx0, cy0 + ch * 2.0f / 3.0f), D2D1::Point2F(cx1, cy0 + ch * 2.0f / 3.0f), g->brush, 0.8f);
        }
        setBrush(rgba(255, 255, 255, 0.92f));
        g->dc->DrawRectangle(cropR, g->brush, 1.5f);
        const float arm = std::min(16.0f, std::min(cw, ch) * 0.25f);
        if (arm >= 4.0f) {
          const float w3 = 3.0f;
          setBrush(rgba(255, 255, 255, 1.0f));
          g->dc->DrawLine(D2D1::Point2F(cx0, cy0), D2D1::Point2F(cx0 + arm, cy0), g->brush, w3);
          g->dc->DrawLine(D2D1::Point2F(cx0, cy0), D2D1::Point2F(cx0, cy0 + arm), g->brush, w3);
          g->dc->DrawLine(D2D1::Point2F(cx1, cy0), D2D1::Point2F(cx1 - arm, cy0), g->brush, w3);
          g->dc->DrawLine(D2D1::Point2F(cx1, cy0), D2D1::Point2F(cx1, cy0 + arm), g->brush, w3);
          g->dc->DrawLine(D2D1::Point2F(cx0, cy1), D2D1::Point2F(cx0 + arm, cy1), g->brush, w3);
          g->dc->DrawLine(D2D1::Point2F(cx0, cy1), D2D1::Point2F(cx0, cy1 - arm), g->brush, w3);
          g->dc->DrawLine(D2D1::Point2F(cx1, cy1), D2D1::Point2F(cx1 - arm, cy1), g->brush, w3);
          g->dc->DrawLine(D2D1::Point2F(cx1, cy1), D2D1::Point2F(cx1, cy1 - arm), g->brush, w3);
          // 4 edge midpoint pills
          const float mx = (cx0 + cx1) * 0.5f, my = (cy0 + cy1) * 0.5f;
          const float eb = std::min(10.0f, arm * 0.7f);
          g->dc->DrawLine(D2D1::Point2F(mx - eb, cy0), D2D1::Point2F(mx + eb, cy0), g->brush, w3);
          g->dc->DrawLine(D2D1::Point2F(mx - eb, cy1), D2D1::Point2F(mx + eb, cy1), g->brush, w3);
          g->dc->DrawLine(D2D1::Point2F(cx0, my - eb), D2D1::Point2F(cx0, my + eb), g->brush, w3);
          g->dc->DrawLine(D2D1::Point2F(cx1, my - eb), D2D1::Point2F(cx1, my + eb), g->brush, w3);
        }
      }

      // 3) Live brush/sampler cursor: precision crosshair + live RGB pill for PickWatermark;
      //    brush ring for SmartBrush (blue), Eraser (orange-red), and Right-drag restore (green).
      if (g->previewHoverInImg && !g->spacePanActive && isEditBrushTool()) {
        if (g->editTool == AppState::EditTool::PickWatermark && !g->rightRestoringStroke) {
          const float hx = g->previewHoverDip.x;
          const float hy = g->previewHoverDip.y;
          const float arm = 8.0f, gap = 2.5f;
          setBrush(rgba(255, 255, 255, 0.90f));
          g->dc->DrawLine(D2D1::Point2F(hx - arm - 1.0f, hy), D2D1::Point2F(hx - gap, hy), g->brush, 2.8f);
          g->dc->DrawLine(D2D1::Point2F(hx + gap, hy), D2D1::Point2F(hx + arm + 1.0f, hy), g->brush, 2.8f);
          g->dc->DrawLine(D2D1::Point2F(hx, hy - arm - 1.0f), D2D1::Point2F(hx, hy - gap), g->brush, 2.8f);
          g->dc->DrawLine(D2D1::Point2F(hx, hy + gap), D2D1::Point2F(hx, hy + arm + 1.0f), g->brush, 2.8f);
          setBrush(rgba(138, 76, 242, 0.96f));
          g->dc->DrawLine(D2D1::Point2F(hx - arm, hy), D2D1::Point2F(hx - gap, hy), g->brush, 1.5f);
          g->dc->DrawLine(D2D1::Point2F(hx + gap, hy), D2D1::Point2F(hx + arm, hy), g->brush, 1.5f);
          g->dc->DrawLine(D2D1::Point2F(hx, hy - arm), D2D1::Point2F(hx, hy - gap), g->brush, 1.5f);
          g->dc->DrawLine(D2D1::Point2F(hx, hy + gap), D2D1::Point2F(hx, hy + arm), g->brush, 1.5f);

          float hnx = 0.0f, hny = 0.0f;
          if (g->previewCleanupCache.valid() &&
              dipToPreviewNorm(g->previewHoverDip, &hnx, &hny, false)) {
            const cv::Mat& wb = g->previewCleanupCache.workBgr;
            const int px = std::clamp((int)std::lround(hnx * (float)(wb.cols - 1)), 0, wb.cols - 1);
            const int py = std::clamp((int)std::lround(hny * (float)(wb.rows - 1)), 0, wb.rows - 1);
            const cv::Vec3b bgr = wb.at<cv::Vec3b>(py, px);
            const std::wstring rgbLbl = L"RGB(" + std::to_wstring((int)bgr[2]) + L"," +
                                        std::to_wstring((int)bgr[1]) + L"," +
                                        std::to_wstring((int)bgr[0]) + L")";
            const float pillW = textWidth(rgbLbl, g->fmtMicro) + 26.0f;
            const float pillH = 20.0f;
            float px0 = hx + 14.0f;
            float py0 = hy - pillH - 10.0f;
            if (px0 + pillW > canvas.right - 6.0f) px0 = hx - pillW - 14.0f;
            if (py0 < canvas.top + 6.0f) py0 = hy + 14.0f;
            const D2D1_RECT_F pr = D2D1::RectF(px0, py0, px0 + pillW, py0 + pillH);
            fillRound(pr, 6.0f, rgba(20, 22, 28, 0.84f));
            strokeRound(pr, 6.0f, 1.0f, rgba(255, 255, 255, 0.22f));
            const D2D1_RECT_F sw = D2D1::RectF(px0 + 5.0f, py0 + 5.0f, px0 + 15.0f, py0 + 15.0f);
            fillRound(sw, 3.0f, rgba((int)bgr[2], (int)bgr[1], (int)bgr[0], 1.0f));
            strokeRound(sw, 3.0f, 0.8f, rgba(255, 255, 255, 0.65f));
            drawText(rgbLbl, g->fmtMicro, D2D1::RectF(px0 + 18.0f, py0, pr.right - 4.0f, pr.bottom),
                     rgba(255, 255, 255, 0.96f));
          }
        } else {
          const float rad = std::max(3.0f, g->editBrushRadiusNorm * minDimDip);
          D2D1_COLOR_F ringCol = rgba(235, 78, 60, 0.92f);
          if (g->rightRestoringStroke) {
            ringCol = rgba(28, 175, 90, 0.95f);
          } else if (g->editTool == AppState::EditTool::SmartBrush) {
            ringCol = g->theme.accent;
          }
          setBrush(rgba(255, 255, 255, 0.85f));
          g->dc->DrawEllipse(D2D1::Ellipse(g->previewHoverDip, rad + 1.0f, rad + 1.0f), g->brush, 1.2f);
          setBrush(ringCol);
          g->dc->DrawEllipse(D2D1::Ellipse(g->previewHoverDip, rad, rad), g->brush, 1.6f);
        }
      }
    }

    // Floating top-right Split Compare toggle pill (only when edits exist & not in Crop mode).
    g->layout.previewComparePill = D2D1::RectF(0, 0, 0, 0);
    if (g->imageCleanup.isActive() && g->editTool != AppState::EditTool::Crop &&
        (canvas.right - canvas.left) >= 180.0f) {
      const std::wstring cmpLbl = g->compareSplitMode ? L"退出对比" : L"对比原图";
      const float iconSz = 12.0f;
      const float pw = textWidth(cmpLbl, g->fmtCaption) + iconSz + 26.0f;
      const float ph = 28.0f;
      const D2D1_RECT_F cmpStage = previewStageRect(canvas);
      const float rightMargin = (dh > (cmpStage.bottom - cmpStage.top) + 4.0f) ? 20.0f : 10.0f;
      const D2D1_RECT_F pr =
          D2D1::RectF(canvas.right - pw - rightMargin, canvas.top + 10.0f, canvas.right - rightMargin,
                      canvas.top + 10.0f + ph);
      g->layout.previewComparePill = pr;
      const bool active = g->compareSplitMode || g->editCompareHolding;
      fillRound(D2D1::RectF(pr.left - 1.0f, pr.top + 2.0f, pr.right + 1.0f, pr.bottom + 4.0f),
                ph * 0.5f, rgba(0, 0, 0, g->dark ? 0.34f : 0.10f));
      fillRound(pr, ph * 0.5f,
                active ? g->theme.accent
                       : (g->comparePillHot
                              ? (g->dark ? rgba(48, 48, 54, 0.95f) : rgba(242, 245, 250, 0.96f))
                              : (g->dark ? rgba(30, 30, 34, 0.90f) : rgba(255, 255, 255, 0.94f))));
      strokeRound(pr, ph * 0.5f, 1.0f, active ? g->theme.accent : g->theme.cardStroke);
      const D2D1_COLOR_F fg = active ? rgba(255, 255, 255, 1.0f) : g->theme.textPrimary;
      const float pcy = (pr.top + pr.bottom) * 0.5f;
      drawIcon(IconKind::Compare, pr.left + 14.0f, pcy, iconSz, fg);
      drawText(cmpLbl, g->fmtCaption,
               D2D1::RectF(pr.left + 14.0f + iconSz * 0.5f + 5.0f, pr.top, pr.right - 8.0f, pr.bottom),
               fg);
    }

    // Floating contextual Smart Action Banner (e.g. "已消除局部红章  [应用到全图]  [×]")
    g->layout.previewSmartBanner = D2D1::RectF(0, 0, 0, 0);
    g->layout.previewSmartApplyBtn = D2D1::RectF(0, 0, 0, 0);
    g->layout.previewSmartCloseBtn = D2D1::RectF(0, 0, 0, 0);
    if (g->editBarOpen &&
        (g->editTool == AppState::EditTool::SmartBrush ||
         g->editTool == AppState::EditTool::PickWatermark) &&
        g->smartBannerKind != AppState::SmartBannerKind::None && !g->smartBannerText.empty()) {
      const bool hasAction = (g->smartBannerKind != AppState::SmartBannerKind::Notice);
      const std::wstring actionLbl =
          (g->smartBannerKind == AppState::SmartBannerKind::AutoDetected) ? L"一键清理" : L"应用到全图";
      const float txtW = textWidth(g->smartBannerText, g->fmtCaption);
      const float actW = hasAction ? (textWidth(actionLbl, g->fmtCaption) + 18.0f) : 0.0f;
      const float clsW = 22.0f;
      const float totalW = std::min(canvas.right - canvas.left - 24.0f,
                                    txtW + actW + clsW + (hasAction ? 32.0f : 24.0f));
      const float ph = 32.0f;
      const float pcx = (canvas.left + canvas.right) * 0.5f;
      const float topRef = (g->layout.previewPageDock.top > canvas.top + 40.0f)
                               ? g->layout.previewPageDock.top
                               : ((g->layout.previewZoomDock.top > canvas.top + 40.0f)
                                      ? g->layout.previewZoomDock.top
                                      : (canvas.bottom - 12.0f));
      const float by = std::max(canvas.top + 44.0f, topRef - ph - 10.0f);
      const D2D1_RECT_F ban = D2D1::RectF(pcx - totalW * 0.5f, by, pcx + totalW * 0.5f, by + ph);
      g->layout.previewSmartBanner = ban;
      fillRound(D2D1::RectF(ban.left - 1.0f, ban.top + 2.0f, ban.right + 1.0f, ban.bottom + 5.0f),
                ph * 0.5f, rgba(0, 0, 0, g->dark ? 0.36f : 0.12f));
      fillRound(ban, ph * 0.5f, g->dark ? rgba(32, 33, 38, 0.94f) : rgba(255, 255, 255, 0.96f));
      strokeRound(ban, ph * 0.5f, 1.0f, g->theme.cardStroke);
      g->layout.previewSmartCloseBtn =
          D2D1::RectF(ban.right - clsW - 5.0f, ban.top + 5.0f, ban.right - 5.0f, ban.bottom - 5.0f);
      float textRight = g->layout.previewSmartCloseBtn.left - 6.0f;
      if (hasAction) {
        g->layout.previewSmartApplyBtn =
            D2D1::RectF(g->layout.previewSmartCloseBtn.left - actW - 4.0f, ban.top + 4.0f,
                        g->layout.previewSmartCloseBtn.left - 4.0f, ban.bottom - 4.0f);
        textRight = g->layout.previewSmartApplyBtn.left - 6.0f;
        fillRound(g->layout.previewSmartApplyBtn, 12.0f,
                  g->smartBannerApplyHot ? g->theme.accentHover : g->theme.accent);
        drawText(actionLbl, g->fmtCaptionWrapCenter, g->layout.previewSmartApplyBtn,
                 rgba(255, 255, 255, 1.0f));
      }
      drawText(g->smartBannerText, g->fmtCaption,
               D2D1::RectF(ban.left + 12.0f, ban.top, textRight,
                           ban.bottom),
               g->theme.textPrimary);
      if (g->smartBannerCloseHot) {
        fillRound(g->layout.previewSmartCloseBtn, 11.0f,
                  g->dark ? rgba(255, 255, 255, 0.12f) : rgba(0, 0, 0, 0.08f));
      }
      drawIcon(IconKind::Close,
               (g->layout.previewSmartCloseBtn.left + g->layout.previewSmartCloseBtn.right) * 0.5f,
               (g->layout.previewSmartCloseBtn.top + g->layout.previewSmartCloseBtn.bottom) * 0.5f,
               9.5f, g->smartBannerCloseHot ? g->theme.textPrimary : g->theme.textSecondary);
    }

    if (g->editCompareHolding && g->imageCleanup.isActive()) {
      const std::wstring cmpTxt = L"原图（松开 \\ 回到清理效果）";
      const float pw = textWidth(cmpTxt, g->fmtCaption) + 22.0f;
      const float ph = 26.0f;
      const float pcx = (canvas.left + canvas.right) * 0.5f;
      const D2D1_RECT_F pill =
          D2D1::RectF(pcx - pw * 0.5f, canvas.top + 10.0f, pcx + pw * 0.5f, canvas.top + 10.0f + ph);
      fillRound(pill, ph * 0.5f,
                g->dark ? rgba(30, 30, 34, 0.92f) : rgba(255, 255, 255, 0.95f));
      strokeRound(pill, ph * 0.5f, 1.0f, g->theme.accent);
      drawText(cmpTxt, g->fmtCaptionWrapCenter, pill, g->theme.accent);
    }

    // P3: Interactive visual layout proofreading boxes overlay
    if (g->layoutBarOpen && dw > 4.0f && dh > 4.0f) {
      const int curPg = currentLayoutPageIndex();
      int orderNum = 0;
      for (int i = 0; i < (int)g->docLayoutBoxes.size(); ++i) {
        const auto& b = g->docLayoutBoxes[(size_t)i];
        if (b.pageIndex != curPg) continue;
        ++orderNum;
        const bool isSel = (i == g->selectedLayoutBox);
        const float bx0 = dst.left + (float)b.x0 * dw;
        const float by0 = dst.top + (float)b.y0 * dh;
        const float bx1 = dst.left + (float)b.x1 * dw;
        const float by1 = dst.top + (float)b.y1 * dh;
        const D2D1_RECT_F rc = D2D1::RectF(bx0, by0, bx1, by1);
        setBrush(layoutKindColor(b.kind, isSel ? 0.24f : 0.13f));
        g->dc->FillRectangle(rc, g->brush);
        setBrush(layoutKindColor(b.kind, isSel ? 1.0f : 0.85f));
        g->dc->DrawRectangle(rc, g->brush, isSel ? 2.4f : 1.6f);
        if (b.kind == "ignore") {
          setBrush(layoutKindColor(b.kind, 0.55f));
          g->dc->DrawLine(D2D1::Point2F(bx0, by0), D2D1::Point2F(bx1, by1), g->brush, 1.2f);
          g->dc->DrawLine(D2D1::Point2F(bx1, by0), D2D1::Point2F(bx0, by1), g->brush, 1.2f);
        }
        // Top-left numbered class badge pill
        const std::wstring badge =
            std::to_wstring(orderNum) + L" · " + layoutKindLabel(b.kind);
        const float bw = std::max(46.0f, textWidth(badge, g->fmtMicro) + 12.0f);
        const float bh = 18.0f;
        const float badgeTop = (by0 - bh - 2.0f >= canvas.top + 2.0f) ? (by0 - bh - 2.0f) : (by0 + 2.0f);
        const D2D1_RECT_F br = D2D1::RectF(bx0, badgeTop, bx0 + bw, badgeTop + bh);
        fillRound(br, 4.0f, layoutKindColor(b.kind, 0.94f));
        drawText(badge, g->fmtMicro, br, rgba(255, 255, 255, 0.98f));

        // 8 resize handles on the currently selected box
        if (isSel) {
          const float mx = (bx0 + bx1) * 0.5f;
          const float my = (by0 + by1) * 0.5f;
          const D2D1_POINT_2F pts[8] = {
              {bx0, by0}, {mx, by0}, {bx1, by0}, {bx1, my},
              {bx1, by1}, {mx, by1}, {bx0, by1}, {bx0, my},
          };
          const float hr = 4.5f;
          for (const auto& hp : pts) {
            const D2D1_RECT_F hrc = D2D1::RectF(hp.x - hr, hp.y - hr, hp.x + hr, hp.y + hr);
            setBrush(rgba(255, 255, 255, 0.98f));
            g->dc->FillRectangle(hrc, g->brush);
            setBrush(layoutKindColor(b.kind, 1.0f));
            g->dc->DrawRectangle(hrc, g->brush, 1.6f);
          }
        }
      }
    }

    // P2: Live source-image sync highlight box for the currently selected table cell
    if (!g->layoutBarOpen && !g->editBarOpen && !g->busy && !g->grid.empty() &&
        g->selRow >= 0 && g->selCol >= 0 && dw > 4.0f && dh > 4.0f) {
      int ar = g->selRow, ac = g->selCol;
      tr::table_edit::resolveAnchor(g->spans, ar, ac);
      if (ar >= 0 && ar < (int)g->cellBoxes.size() && ac >= 0 &&
          ac < (int)g->cellBoxes[(size_t)ar].size()) {
        const tr::CellNormRect& nb = g->cellBoxes[(size_t)ar][(size_t)ac];
        if (nb.valid()) {
          const float bx0 = dst.left + nb.x0 * dw;
          const float by0 = dst.top + nb.y0 * dh;
          const float bx1 = dst.left + nb.x1 * dw;
          const float by1 = dst.top + nb.y1 * dh;
          const auto* flg = g->activeProofreadReport.flagAt(ar, ac);
          const bool sumErr = flg && flg->hasSumMismatch;
          const bool isLow = flg && !sumErr;
          const float cf = flg ? flg->modelConf : -1.0f;
          const D2D1_COLOR_F strokeCol =
              sumErr ? rgba(220, 38, 38, 0.96f)
                     : (isLow ? (cf < 0.72f ? rgba(220, 38, 38, 0.95f) : rgba(217, 119, 6, 0.95f))
                              : g->theme.accent);
          const D2D1_COLOR_F fillCol =
              sumErr ? rgba(239, 68, 68, 0.20f)
                     : (isLow ? rgba(245, 158, 11, 0.18f) : rgba(37, 99, 235, 0.14f));
          const D2D1_RECT_F rc = D2D1::RectF(bx0, by0, bx1, by1);
          setBrush(fillCol);
          g->dc->FillRectangle(rc, g->brush);
          setBrush(strokeCol);
          g->dc->DrawRectangle(rc, g->brush, 2.2f);
          std::wstring tag = utf8ToWide(tr::ooxml::colName(ac)) + std::to_wstring(ar + 1);
          if (sumErr) {
            tag += L" · 合计异常";
          } else if (isLow) {
            tag += L" · " + std::to_wstring((int)std::lround(cf * 100.0f)) + L"%";
          }
          const float tw = std::max(34.0f, textWidth(tag, g->fmtMicro) + 10.0f);
          const float th = 17.0f;
          const float topY = (by0 - th - 2.0f >= canvas.top + 2.0f) ? (by0 - th - 2.0f) : (by1 + 2.0f);
          const D2D1_RECT_F pill = D2D1::RectF(bx0, topY, bx0 + tw, topY + th);
          fillRound(pill, 4.0f, strokeCol);
          drawText(tag, g->fmtMicro, pill, rgba(255, 255, 255, 0.98f));
        }
      }
    }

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

    // Slim Fluent vertical scrollbar on the right edge of previewCanvas when image overflows vertically.
    const D2D1_RECT_F sbStage = previewStageRect(canvas);
    const float sbStageH = std::max(1.0f, sbStage.bottom - sbStage.top);
    if (dh > sbStageH + 4.0f && (sbStage.bottom - sbStage.top) > 60.0f) {
      const float trackTop = sbStage.top + 8.0f;
      const float trackBot = sbStage.bottom - 8.0f;
      const float trackH = std::max(24.0f, trackBot - trackTop);
      const float maxPanY = (dh - sbStageH) * 0.5f + 14.0f;
      const float t =
          (maxPanY > 0.5f) ? std::clamp((maxPanY - g->previewPanY) / (2.0f * maxPanY), 0.0f, 1.0f)
                           : 0.0f;
      const float thumbH = std::clamp(trackH * (sbStageH / dh), 32.0f, trackH);
      const float thumbTop = trackTop + t * (trackH - thumbH);
      const float w = (g->previewVThumbHot || g->previewVThumbDown) ? 8.0f : 6.0f;
      if (g->previewVThumbHot || g->previewVThumbDown) {
        fillRound(D2D1::RectF(canvas.right - 12.0f, trackTop, canvas.right - 2.0f, trackBot),
                  5.0f, g->dark ? rgba(255, 255, 255, 0.06f) : rgba(0, 0, 0, 0.04f));
      }
      g->previewVThumbRect =
          D2D1::RectF(canvas.right - w - 3.0f, thumbTop, canvas.right - 3.0f, thumbTop + thumbH);
      fillRound(g->previewVThumbRect, w * 0.5f,
                (g->previewVThumbHot || g->previewVThumbDown) ? g->theme.scrollThumbHover
                                                              : g->theme.scrollThumb);
    }

    // Minimalist floating capsules (soft layered shadow + 8px radius matching the rest of the UI).
    auto paintFloatingDock = [&](const D2D1_RECT_F& dock, bool emphasized) {
      if (dock.right <= dock.left || dock.bottom <= dock.top) return;
      const float dockR = 8.0f;
      const float bgAlpha = emphasized ? (g->dark ? 0.94f : 0.96f) : (g->dark ? 0.78f : 0.84f);
      fillRound(D2D1::RectF(dock.left - 1.5f, dock.top + 1.0f, dock.right + 1.5f, dock.bottom + 3.0f),
                dockR + 1.5f, rgba(0, 0, 0, g->dark ? 0.16f : 0.035f));
      fillRound(D2D1::RectF(dock.left - 0.5f, dock.top + 0.5f, dock.right + 0.5f, dock.bottom + 1.5f),
                dockR + 0.5f, rgba(0, 0, 0, g->dark ? 0.22f : 0.045f));
      fillRound(dock, dockR,
                g->dark ? rgba(32, 32, 36, bgAlpha) : rgba(255, 255, 255, bgAlpha));
      strokeRound(dock, dockR, 1.0f, g->theme.cardStroke);
    };
    paintFloatingDock(g->layout.previewPageDock, true);
    paintFloatingDock(g->layout.previewZoomDock, g->previewZoomExpanded);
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

void paintRecognitionProgress(const D2D1_RECT_F& body) {
  g->dc->PushAxisAlignedClip(body, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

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
  fillRound(box, kRadiusCard, g->theme.cardFillSecondary);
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

float paintKeycapRow(const std::vector<std::wstring>& keys, float startX, float midY,
                     float maxRight, bool accentStyle, bool dimmed);
std::vector<std::wstring> hotkeyTokens(UINT mods, UINT vk);

bool getSelectionBounds(int& r1, int& c1, int& r2, int& c2) {
  if (!g || g->grid.empty() || g->colWidths.empty()) return false;
  const int rows = (int)g->grid.size();
  const int cols = (int)g->colWidths.size();
  if (g->selRow < 0 || g->selCol < 0 || g->selRow >= rows || g->selCol >= cols) return false;
  int er = (g->selEndRow >= 0 && g->selEndRow < rows) ? g->selEndRow : g->selRow;
  int ec = (g->selEndCol >= 0 && g->selEndCol < cols) ? g->selEndCol : g->selCol;
  r1 = std::min(g->selRow, er);
  r2 = std::max(g->selRow, er);
  c1 = std::min(g->selCol, ec);
  c2 = std::max(g->selCol, ec);
  tr::table_edit::expandSelectionForMerges(g->grid, g->spans, r1, c1, r2, c2);
  return true;
}

std::wstring formatSelectionCoord() {
  int r1 = -1, c1 = -1, r2 = -1, c2 = -1;
  if (!getSelectionBounds(r1, c1, r2, c2)) return L"";
  std::wstring coord = excelColNameW(c1) + std::to_wstring(r1 + 1);
  if (r2 > r1 || c2 > c1) {
    coord += L":" + excelColNameW(c2) + std::to_wstring(r2 + 1);
  }
  return coord;
}

std::wstring cellEditorDisplayText(int& outCompStart, int& outCompLen, int& outCaretDisp) {
  int caret = std::clamp(g->editCaret, 0, (int)g->editText.size());
  outCompStart = caret;
  outCompLen = (int)g->imeCompStr.size();
  outCaretDisp = caret + outCompLen;
  if (g->imeCompStr.empty()) return g->editText;
  std::wstring disp = g->editText;
  disp.insert((size_t)caret, g->imeCompStr);
  return disp;
}

void paintFormulaBar() {
  const D2D1_RECT_F& fb = g->layout.tableFormulaBar;
  if (fb.bottom <= fb.top) return;

  setBrush(g->theme.cardFillSecondary);
  g->dc->FillRectangle(fb, g->brush);

  // Name Box (active cell / range coordinate, e.g. A1 or B2:D4)
  const D2D1_RECT_F& nb = g->layout.tableNameBox;
  fillRound(nb, 4.0f, g->theme.ctrlFill);
  strokeRound(nb, 4.0f, 1.0f, g->theme.ctrlStroke);
  std::wstring coord = formatSelectionCoord();
  if (!coord.empty()) {
    drawText(coord, g->fmtMicro, nb, g->theme.textPrimary);
  }

  // "fx" badge between Name Box and Formula Input
  D2D1_RECT_F fxRect = D2D1::RectF(nb.right + 4.0f, fb.top, g->layout.tableFormulaInput.left - 4.0f, fb.bottom);
  drawText(L"fx", g->fmtCaption, fxRect, g->theme.textTertiary);

  // Formula Input Box
  const D2D1_RECT_F& inp = g->layout.tableFormulaInput;
  const bool fbFocused = g->cellEditing && g->cellEditInFormulaBar;
  fillRound(inp, 4.0f, g->theme.cardFill);
  strokeRound(inp, 4.0f, fbFocused ? 1.5f : 1.0f,
              fbFocused ? g->theme.accent : g->theme.ctrlStroke);

  std::wstring text;
  int compStart = 0, compLen = 0, caretDisp = 0;
  if (g->cellEditing) {
    text = cellEditorDisplayText(compStart, compLen, caretDisp);
  } else if (g->selRow >= 0 && g->selRow < (int)g->grid.size() &&
             g->selCol >= 0 && g->selCol < (int)g->grid[(size_t)g->selRow].size()) {
    text = utf8ToWide(g->grid[(size_t)g->selRow][(size_t)g->selCol]);
  }
  // Replace newlines with visible symbol in single-line formula bar preview
  std::wstring flat = text;
  for (wchar_t& ch : flat) {
    if (ch == L'\r' || ch == L'\n') ch = L'\x21B5';
  }

  D2D1_RECT_F inner = D2D1::RectF(inp.left + 8.0f, inp.top + 1.0f, inp.right - 8.0f, inp.bottom - 1.0f);
  const float innerW = std::max(1.0f, inner.right - inner.left);
  IDWriteTextFormat* fmt = g->fmtBody;

  // Keep caret visible horizontally inside formula bar
  float caretX = 0.0f;
  if (fbFocused) {
    caretX = textWidth(flat.substr(0, (size_t)std::clamp(caretDisp, 0, (int)flat.size())), fmt);
    if (caretX - g->formulaScrollX > innerW - 4.0f) {
      g->formulaScrollX = caretX - (innerW - 4.0f);
    } else if (caretX - g->formulaScrollX < 0.0f) {
      g->formulaScrollX = caretX;
    }
    if (g->formulaScrollX < 0.0f) g->formulaScrollX = 0.0f;
  } else {
    g->formulaScrollX = 0.0f;
  }

  g->dc->PushAxisAlignedClip(inner, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
  if (fbFocused && g->imeCompStr.empty() && g->editSelAnchor != g->editCaret) {
    int s1 = std::clamp(std::min(g->editSelAnchor, g->editCaret), 0, (int)flat.size());
    int s2 = std::clamp(std::max(g->editSelAnchor, g->editCaret), 0, (int)flat.size());
    float x1 = inner.left - g->formulaScrollX + textWidth(flat.substr(0, (size_t)s1), fmt);
    float x2 = inner.left - g->formulaScrollX + textWidth(flat.substr(0, (size_t)s2), fmt);
    setBrush(g->theme.accentSubtle);
    g->dc->FillRectangle(D2D1::RectF(x1, inner.top + 3.0f, x2, inner.bottom - 3.0f), g->brush);
  }
  if (!flat.empty()) {
    D2D1_RECT_F tr = D2D1::RectF(inner.left - g->formulaScrollX, inner.top,
                                 inner.left - g->formulaScrollX + std::max(innerW, textWidth(flat, fmt) + 24.0f),
                                 inner.bottom);
    drawText(flat, fmt, tr, g->theme.textPrimary);
    if (fbFocused && compLen > 0) {
      float cx1 = inner.left - g->formulaScrollX + textWidth(flat.substr(0, (size_t)compStart), fmt);
      float cx2 = inner.left - g->formulaScrollX + textWidth(flat.substr(0, (size_t)(compStart + compLen)), fmt);
      setBrush(g->theme.accent);
      g->dc->DrawLine(D2D1::Point2F(cx1, inner.bottom - 4.0f), D2D1::Point2F(cx2, inner.bottom - 4.0f),
                      g->brush, 1.5f);
    }
  } else if (!fbFocused && g->selRow >= 0) {
    drawText(L"点击此处或直接输入修改当前单元格", g->fmtCaption, inner, g->theme.textTertiary);
  }
  if (fbFocused && g->caretPhase) {
    float cx = inner.left - g->formulaScrollX + caretX;
    setBrush(g->theme.textPrimary);
    g->dc->DrawLine(D2D1::Point2F(cx, inner.top + 4.0f), D2D1::Point2F(cx, inner.bottom - 4.0f),
                    g->brush, 1.5f);
  }
  g->dc->PopAxisAlignedClip();

  setBrush(g->theme.divider);
  g->dc->DrawLine(D2D1::Point2F(fb.left, fb.bottom), D2D1::Point2F(fb.right, fb.bottom), g->brush, 1.0f);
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
      drawText(L"按 Esc 或点击下方「取消识别」可中止", g->fmtCaption,
               D2D1::RectF(badge.right + 10.0f, hdr.top, hdr.right - 14.0f, hdr.bottom),
               g->theme.textTertiary);
    }
  } else if (!g->grid.empty()) {
    float toolbarLeft = hdr.right - 14.0f;
    if (g->tables.size() > 1) {
      if (Ctrl* prev = findCtrl(kCtrlTablePrev); prev && prev->visible) {
        toolbarLeft = std::min(toolbarLeft, prev->rect.left - 10.0f);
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

    std::wstring coord = formatSelectionCoord();
    if (!coord.empty()) {
      if (g->selRow >= 0 && g->selCol >= 0) {
        int ar = g->selRow, ac = g->selCol;
        tr::table_edit::resolveAnchor(g->spans, ar, ac);
        const auto* flg = g->activeProofreadReport.flagAt(ar, ac);
        if (flg && flg->hasSumMismatch) {
          coord += L" · 合计异常";
        } else if (flg && flg->modelConf >= 0.0f && flg->modelConf < 0.85f) {
          coord += L" · 置信度 " + std::to_wstring((int)std::lround(flg->modelConf * 100.0f)) + L"%";
        } else if (flg) {
          coord += L" · 待复核";
        } else if (ar >= 0 && ar < (int)g->cellMeta.size() && ac >= 0 &&
                   ac < (int)g->cellMeta[(size_t)ar].size() &&
                   g->cellMeta[(size_t)ar][(size_t)ac].isVerificationValidFor(
                       (ac < (int)g->grid[(size_t)ar].size()) ? g->grid[(size_t)ar][(size_t)ac] : "")) {
          coord += L" · 已核对";
        }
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
      drawText(L"直接输入/双击编辑 · 拖选多格 · Ctrl+Z 撤销 · 右键插删/合并", g->fmtCaption,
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

  if (g->busy) {
    paintRecognitionProgress(body);
    return;
  }

  if (!g->grid.empty()) {
    paintFormulaBar();
  }

  if (g->tables.size() > 1) {
    Ctrl* prev = findCtrl(kCtrlTablePrev);
    Ctrl* next = findCtrl(kCtrlTableNext);
    if (prev && next && prev->visible && next->visible) {
      const D2D1_RECT_F pill =
          D2D1::RectF(prev->rect.left - 2.0f, midY - 13.0f, next->rect.right + 2.0f, midY + 13.0f);
      fillRound(pill, kRadiusCtrl, g->theme.cardFillSecondary);
      strokeRound(pill, kRadiusCtrl, 1.0f, g->theme.ctrlStroke);
      std::wstring label = L"表 " + std::to_wstring(g->activeTable + 1) + L"/" +
                           std::to_wstring(g->tables.size());
      drawText(label, g->fmtMicro,
               D2D1::RectF(prev->rect.right, midY - 12.0f, next->rect.left, midY + 12.0f),
               g->theme.textPrimary);
    }
  }

  if (g->grid.empty()) {
    const float bcx = (body.left + body.right) * 0.5f;
    const float bcy = (body.top + body.bottom) * 0.5f;
    const float bw = std::max(0.0f, body.right - body.left);
    if (!g->imagePath.empty()) {
      const float cardW = std::min(300.0f, std::max(180.0f, bw - 32.0f));
      D2D1_RECT_F rc = D2D1::RectF(bcx - cardW * 0.5f, bcy - 92.0f, bcx + cardW * 0.5f, bcy + 88.0f);
      fillRound(rc, 12.0f, g->theme.cardFillSecondary);
      strokeRound(rc, 12.0f, 1.0f, g->theme.cardStroke);
      fillRound(D2D1::RectF(bcx - 21.0f, bcy - 72.0f, bcx + 21.0f, bcy - 30.0f), 21.0f,
                g->theme.accentSubtle);
      drawIcon(IconKind::Spreadsheet, bcx, bcy - 51.0f, 19.0f, g->theme.accent);
      drawText(L"文件已就绪，点击开始识别", g->fmtBodyCenter,
               D2D1::RectF(rc.left + 12.0f, bcy - 22.0f, rc.right - 12.0f, bcy),
               g->theme.textPrimary);
      std::wstring sub =
          (g->pdfPageCount > 1)
              ? (L"共 " + std::to_wstring(g->pdfPageCount) + L" 页，可在左侧选择页码范围")
              : L"完成后可直接编辑、复制或导出 Excel";
      drawText(sub, g->fmtCaptionWrapCenter,
               D2D1::RectF(rc.left + 12.0f, bcy + 1.0f, rc.right - 12.0f, bcy + 20.0f),
               g->theme.textTertiary);
    } else {
      const bool hasGlobalHk = !g->shortcuts[kScGlobalClipboard].empty();
      const float cardW = std::min(324.0f, std::max(210.0f, bw - 32.0f));
      const float cardH = hasGlobalHk ? 204.0f : 162.0f;
      D2D1_RECT_F rc = D2D1::RectF(bcx - cardW * 0.5f, bcy - cardH * 0.5f,
                                   bcx + cardW * 0.5f, bcy + cardH * 0.5f);
      fillRound(rc, 12.0f, g->theme.cardFillSecondary);
      strokeRound(rc, 12.0f, 1.0f, g->theme.cardStroke);
      drawText(L"三步把图片 / PDF 转为 Excel", g->fmtBodyStrong,
               D2D1::RectF(rc.left + 18.0f, rc.top + 16.0f, rc.right - 18.0f, rc.top + 38.0f),
               g->theme.textPrimary);
      const wchar_t* stepNums[3] = {L"1", L"2", L"3"};
      const wchar_t* steps[3] = {
          L"拖入文件，或按 Ctrl+V 粘贴截图",
          L"点击「开始识别」（或开启自动识别）",
          L"一键复制表格、导出 Excel 或写入 WPS",
      };
      for (int i = 0; i < 3; ++i) {
        const float sy = rc.top + 49.0f + i * 32.0f;
        const float mid = sy + 12.0f;
        const D2D1_RECT_F numBadge = D2D1::RectF(rc.left + 18.0f, mid - 9.5f,
                                                 rc.left + 37.0f, mid + 9.5f);
        fillRound(numBadge, 9.5f, g->theme.accentSubtle);
        drawText(stepNums[i], g->fmtMicro, numBadge, g->theme.accent);
        drawText(steps[i], g->fmtBody,
                 D2D1::RectF(rc.left + 45.0f, sy, rc.right - 16.0f, sy + 24.0f),
                 g->theme.textSecondary);
      }
      if (hasGlobalHk) {
        const float divY = rc.bottom - 44.0f;
        setBrush(g->theme.divider);
        g->dc->DrawLine(D2D1::Point2F(rc.left + 16.0f, divY),
                        D2D1::Point2F(rc.right - 16.0f, divY), g->brush, 1.0f);
        const float hkMidY = (divY + rc.bottom) * 0.5f;
        const std::wstring prefix = L"全局按";
        const float pw = textWidth(prefix, g->fmtCaption);
        drawText(prefix, g->fmtCaption,
                 D2D1::RectF(rc.left + 18.0f, divY, rc.left + 20.0f + pw, rc.bottom),
                 g->theme.textTertiary);
        std::vector<std::wstring> tokens = hotkeyTokens(
            g->shortcuts[kScGlobalClipboard].mods, g->shortcuts[kScGlobalClipboard].vk);
        float endX = paintKeycapRow(tokens, rc.left + 24.0f + pw, hkMidY, rc.right - 88.0f,
                                    false, false);
        drawText(L"识别剪贴板", g->fmtCaption,
                 D2D1::RectF(endX + 6.0f, divY, rc.right - 14.0f, rc.bottom),
                 g->theme.textTertiary);
      }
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
    btn100->checked = g->tableZoomExpanded && !g->tableFitMode && std::fabs(tm.zoom - 1.0f) < 0.02f;
  }
  ensureTableZoomFormats(tm.zoom);

  const int totalRows = (int)g->grid.size();
  const int totalCols = (int)g->colWidths.size();

  // Active selection range (for highlighting matching Excel column letters, row numbers, and cells).
  int selR1 = -1, selR2 = -1, selC1 = -1, selC2 = -1;
  const bool hasSelection = getSelectionBounds(selR1, selC1, selR2, selC2);
  const bool multiCellSel = hasSelection && (selR2 > selR1 || selC2 > selC1);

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
  g->fillHandleRect = D2D1::RectF(0, 0, 0, 0);
  g->activeCellEditorRect = D2D1::RectF(0, 0, 0, 0);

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

      const bool isActiveCell = (row == g->selRow && c == g->selCol);
      const bool inSelRange = hasSelection && (row <= selR2 && rEnd - 1 >= selR1 &&
                                               c <= selC2 && cEnd - 1 >= selC1);
      const bool isHovered = (row == g->hoverRow && c == g->hoverCol);
      const auto* cellFlag = g->activeProofreadReport.flagAt(row, c);
      const float cellConfVal = cellFlag ? cellFlag->modelConf : -1.0f;
      const bool cellSumErr = (cellFlag != nullptr && cellFlag->hasSumMismatch);
      const bool cellLowConf = (cellFlag != nullptr && !cellSumErr);
      if (inSelRange && (!isActiveCell || !multiCellSel)) {
        setBrush(g->theme.accentSubtle);
        g->dc->FillRectangle(D2D1::RectF(x1, y1, x2, y2), g->brush);
      } else if (isHovered && !g->cellEditing) {
        setBrush(g->theme.gridRowHover);
        g->dc->FillRectangle(D2D1::RectF(x1, y1, x2, y2), g->brush);
      } else if (cellSumErr) {
        setBrush(g->dark ? rgba(239, 68, 68, 0.24f) : rgba(239, 68, 68, 0.14f));
        g->dc->FillRectangle(D2D1::RectF(x1, y1, x2, y2), g->brush);
      } else if (cellLowConf) {
        const D2D1_COLOR_F warnTint =
            (cellConfVal < 0.72f)
                ? (g->dark ? rgba(239, 68, 68, 0.20f) : rgba(239, 68, 68, 0.11f))
                : (g->dark ? rgba(245, 158, 11, 0.20f) : rgba(245, 158, 11, 0.12f));
        setBrush(warnTint);
        g->dc->FillRectangle(D2D1::RectF(x1, y1, x2, y2), g->brush);
      }
      if (cellSumErr || cellLowConf) {
        const float ms = std::clamp(6.0f * tm.zoom, 4.0f, 8.0f);
        setBrush((cellSumErr || cellConfVal < 0.72f) ? rgba(220, 38, 38, 0.92f)
                                                     : rgba(217, 119, 6, 0.92f));
        g->dc->FillRectangle(D2D1::RectF(x2 - ms, y1, x2, y1 + ms), g->brush);
      }

      if (c < (int)g->grid[row].size() && !g->grid[row][c].empty()) {
        if (g->cellEditing && !g->cellEditInFormulaBar && row == g->editRow && c == g->editCol) {
          // Drawn by the inline cell editor overlay below.
        } else {
        std::wstring text = utf8ToWide(g->grid[row][c]);
        IDWriteTextFormat* centerFmt =
            g->fmtCellZoomCenter ? g->fmtCellZoomCenter
                                 : (g->fmtCellWrapCenter ? g->fmtCellWrapCenter : g->fmtBodyCenter);
        IDWriteTextFormat* leadFmt =
            g->fmtCellZoom ? g->fmtCellZoom : (g->fmtCellWrap ? g->fmtCellWrap : g->fmtBody);
        IDWriteTextFormat* rightFmt = g->fmtCellZoomRight ? g->fmtCellZoomRight : leadFmt;
        const tr::CellAlign cellAlign = tr::table_edit::alignAt(g->aligns, row, c);
        IDWriteTextFormat* fmt = leadFmt;
        if (cellAlign == tr::CellAlign::Center) {
          fmt = centerFmt;
        } else if (cellAlign == tr::CellAlign::Right) {
          fmt = rightFmt;
        } else if (cellAlign == tr::CellAlign::Left) {
          fmt = leadFmt;
        } else {
          fmt = (span.colspan > 1 || span.rowspan > 1) ? centerFmt : leadFmt;
        }
        const float cellPadX = std::clamp(7.0f * tm.zoom, 2.0f, 16.0f);
        const float cellPadY = std::clamp(2.0f * tm.zoom, 1.0f, 8.0f);
        D2D1_RECT_F textRect = D2D1::RectF(x1 + cellPadX, y1 + cellPadY, x2 - cellPadX, y2 - cellPadY);
        drawText(text, fmt, textRect, g->theme.textPrimary);
        }
      }

      // Draw crisp outer gridlines of this anchor cell (no internal lines inside merges).
      setBrush(g->theme.gridLine);
      g->dc->DrawLine(D2D1::Point2F(x2, y1), D2D1::Point2F(x2, y2), g->brush, 1.0f);
      g->dc->DrawLine(D2D1::Point2F(x1, y2), D2D1::Point2F(x2, y2), g->brush, 1.0f);
    }
  }

  if (hasSelection && selR2 + 1 < (int)tm.rowY.size() && selC2 + 1 < (int)tm.colX.size()) {
    D2D1_RECT_F selFrameRect = D2D1::RectF(
        originX + tm.colX[selC1], originY + tm.rowY[selR1],
        originX + tm.colX[selC2 + 1], originY + tm.rowY[selR2 + 1]);
    setBrush(g->theme.accent);
    g->dc->DrawRectangle(
        D2D1::RectF(selFrameRect.left + 0.75f, selFrameRect.top + 0.75f,
                    selFrameRect.right - 0.75f, selFrameRect.bottom - 0.75f),
        g->brush, 2.0f);

    // Classic Excel bottom-right fill handle square
    if (!g->cellEditing) {
      const float hs = 4.0f;
      g->fillHandleRect = D2D1::RectF(selFrameRect.right - hs, selFrameRect.bottom - hs,
                                      selFrameRect.right + hs, selFrameRect.bottom + hs);
      setBrush(g->theme.cardFill);
      g->dc->FillRectangle(D2D1::RectF(g->fillHandleRect.left - 1.0f, g->fillHandleRect.top - 1.0f,
                                       g->fillHandleRect.right + 1.0f, g->fillHandleRect.bottom + 1.0f),
                           g->brush);
      setBrush(g->theme.accent);
      g->dc->FillRectangle(g->fillHandleRect, g->brush);
    }

    // Fill-handle preview outline while dragging
    if (g->gridDrag == AppState::GridDragMode::FillHandle &&
        g->fillEndRow >= 0 && g->fillEndCol >= 0) {
      int fr1 = std::min(selR1, g->fillEndRow);
      int fr2 = std::max(selR2, g->fillEndRow);
      int fc1 = std::min(selC1, g->fillEndCol);
      int fc2 = std::max(selC2, g->fillEndCol);
      if (fr2 + 1 < (int)tm.rowY.size() && fc2 + 1 < (int)tm.colX.size()) {
        D2D1_RECT_F fRect = D2D1::RectF(
            originX + tm.colX[fc1] + 1.0f, originY + tm.rowY[fr1] + 1.0f,
            originX + tm.colX[fc2 + 1] - 1.0f, originY + tm.rowY[fr2 + 1] - 1.0f);
        setBrush(g->theme.accent);
        g->dc->DrawRectangle(fRect, g->brush, 1.5f, g->dashStroke);
      }
    }
  }

  // Inline Cell Editor Overlay (rendered directly over the active cell like Excel)
  if (g->cellEditing && !g->cellEditInFormulaBar &&
      g->editRow >= 0 && g->editRow < totalRows && g->editCol >= 0 && g->editCol < totalCols) {
    tr::CellSpan esp = gridSpanAt(g->editRow, g->editCol);
    int rEnd = std::min(totalRows, g->editRow + std::max(1, esp.rowspan));
    int cEnd = std::min(totalCols, g->editCol + std::max(1, esp.colspan));
    float ex1 = originX + tm.colX[g->editCol];
    float ex2 = originX + tm.colX[cEnd];
    float ey1 = originY + tm.rowY[g->editRow];
    float ey2 = originY + tm.rowY[rEnd];

    IDWriteTextFormat* fmt =
        g->fmtCellZoom ? g->fmtCellZoom : (g->fmtCellWrap ? g->fmtCellWrap : g->fmtBody);
    const float padX = std::clamp(7.0f * tm.zoom, 3.0f, 16.0f);
    const float padY = std::clamp(3.0f * tm.zoom, 2.0f, 8.0f);

    int compStart = 0, compLen = 0, caretDisp = 0;
    std::wstring disp = cellEditorDisplayText(compStart, compLen, caretDisp);

    // Expand editor box height/width slightly if wrapped text needs more room
    float minBoxW = std::max(ex2 - ex1, 60.0f);
    float availW = std::max(24.0f, minBoxW - padX * 2.0f);
    float needH = measureWrappedTextHeight(disp.empty() ? L" " : disp, fmt, availW) + padY * 2.0f + 4.0f;
    if (ey1 + needH > ey2) {
      ey2 = std::min(dataClip.bottom - 1.0f, ey1 + needH);
    }
    if (ex2 < ex1 + minBoxW) {
      ex2 = std::min(dataClip.right - 1.0f, ex1 + minBoxW);
    }
    D2D1_RECT_F edRect = D2D1::RectF(ex1, ey1, ex2, ey2);
    g->activeCellEditorRect = edRect;

    setBrush(g->theme.cardFill);
    g->dc->FillRectangle(edRect, g->brush);
    setBrush(g->theme.accent);
    g->dc->DrawRectangle(D2D1::RectF(edRect.left + 0.75f, edRect.top + 0.75f,
                                     edRect.right - 0.75f, edRect.bottom - 0.75f),
                         g->brush, 2.0f);

    D2D1_RECT_F textArea = D2D1::RectF(edRect.left + padX, edRect.top + padY,
                                       edRect.right - padX, edRect.bottom - padY);
    const float layW = std::max(1.0f, textArea.right - textArea.left);
    const float layH = std::max(1.0f, textArea.bottom - textArea.top);
    IDWriteTextLayout* layout = nullptr;
    if (g->dwrite && fmt &&
        SUCCEEDED(g->dwrite->CreateTextLayout(disp.c_str(), (UINT32)disp.size(), fmt, layW, layH,
                                              &layout))) {
      layout->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
      layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
      layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);

      g->dc->PushAxisAlignedClip(textArea, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

      // Selection highlight inside inline editor
      if (g->imeCompStr.empty() && g->editSelAnchor != g->editCaret) {
        int s1 = std::clamp(std::min(g->editSelAnchor, g->editCaret), 0, (int)disp.size());
        int s2 = std::clamp(std::max(g->editSelAnchor, g->editCaret), 0, (int)disp.size());
        if (s2 > s1) {
          UINT32 hitCount = 0;
          layout->HitTestTextRange((UINT32)s1, (UINT32)(s2 - s1), textArea.left, textArea.top,
                                   nullptr, 0, &hitCount);
          if (hitCount > 0) {
            std::vector<DWRITE_HIT_TEST_METRICS> htm(hitCount);
            if (SUCCEEDED(layout->HitTestTextRange((UINT32)s1, (UINT32)(s2 - s1),
                                                   textArea.left, textArea.top,
                                                   htm.data(), hitCount, &hitCount))) {
              setBrush(g->theme.accentSubtle);
              for (UINT32 k = 0; k < hitCount; ++k) {
                g->dc->FillRectangle(D2D1::RectF(htm[k].left, htm[k].top,
                                                 htm[k].left + htm[k].width,
                                                 htm[k].top + htm[k].height),
                                     g->brush);
              }
            }
          }
        }
      }

      // IME composition underline
      if (compLen > 0) {
        UINT32 hitCount = 0;
        layout->HitTestTextRange((UINT32)compStart, (UINT32)compLen, textArea.left, textArea.top,
                                 nullptr, 0, &hitCount);
        if (hitCount > 0) {
          std::vector<DWRITE_HIT_TEST_METRICS> htm(hitCount);
          if (SUCCEEDED(layout->HitTestTextRange((UINT32)compStart, (UINT32)compLen,
                                                 textArea.left, textArea.top,
                                                 htm.data(), hitCount, &hitCount))) {
            setBrush(g->theme.accent);
            for (UINT32 k = 0; k < hitCount; ++k) {
              float uy = htm[k].top + htm[k].height - 1.0f;
              g->dc->DrawLine(D2D1::Point2F(htm[k].left, uy),
                              D2D1::Point2F(htm[k].left + htm[k].width, uy), g->brush, 1.5f);
            }
          }
        }
      }

      setBrush(g->theme.textPrimary);
      g->dc->DrawTextLayout(D2D1::Point2F(textArea.left, textArea.top), layout, g->brush);

      if (g->caretPhase) {
        FLOAT cx = 0.0f, cy = 0.0f;
        DWRITE_HIT_TEST_METRICS cm{};
        UINT32 pos = (UINT32)std::clamp(caretDisp, 0, (int)disp.size());
        if (SUCCEEDED(layout->HitTestTextPosition(pos, FALSE, &cx, &cy, &cm))) {
          float x = textArea.left + cx;
          float yTop = textArea.top + cm.top;
          float yBot = yTop + std::max(12.0f, cm.height);
          setBrush(g->theme.textPrimary);
          g->dc->DrawLine(D2D1::Point2F(x, yTop), D2D1::Point2F(x, yBot), g->brush, 1.5f);
        }
      }
      g->dc->PopAxisAlignedClip();
      layout->Release();
    }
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

  // 5.5) Minimalist floating zoom pill anchored at the bottom-right of the DataGrid
  if (g->layout.tableZoomDock.right > g->layout.tableZoomDock.left &&
      g->layout.tableZoomDock.bottom > g->layout.tableZoomDock.top) {
    const D2D1_RECT_F& dock = g->layout.tableZoomDock;
    const float dockR = 8.0f;
    const float bgAlpha = g->tableZoomExpanded ? (g->dark ? 0.94f : 0.96f) : (g->dark ? 0.78f : 0.84f);
    fillRound(D2D1::RectF(dock.left - 1.5f, dock.top + 1.0f, dock.right + 1.5f, dock.bottom + 3.0f),
              dockR + 1.5f, rgba(0, 0, 0, g->dark ? 0.16f : 0.035f));
    fillRound(D2D1::RectF(dock.left - 0.5f, dock.top + 0.5f, dock.right + 0.5f, dock.bottom + 1.5f),
              dockR + 0.5f, rgba(0, 0, 0, g->dark ? 0.22f : 0.045f));
    fillRound(dock, dockR,
              g->dark ? rgba(32, 32, 36, bgAlpha) : rgba(255, 255, 255, bgAlpha));
    strokeRound(dock, dockR, 1.0f, g->theme.cardStroke);
  }

  // 6) Contextual Result Action Bar docked at the bottom of the Result Card
  const D2D1_RECT_F& ftr = g->layout.tableFooter;
  if (ftr.bottom > ftr.top) {
    // Clip to ftr and draw a rounded rect extended upward so only the bottom corners match tableCard.
    g->dc->PushAxisAlignedClip(ftr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    fillRound(D2D1::RectF(ftr.left, ftr.top - kRadiusCard, ftr.right, ftr.bottom),
              kRadiusCard - 1.0f, g->theme.cardFillSecondary);
    g->dc->PopAxisAlignedClip();
    setBrush(g->theme.divider);
    g->dc->DrawLine(D2D1::Point2F(card.left + 1.0f, ftr.top),
                    D2D1::Point2F(card.right - 1.0f, ftr.top), g->brush, 1.0f);
  }
}

void paintControls() {
  auto paintOne = [&](int i) {
    const Ctrl& c = g->controls[i];
    if (!c.visible) return;
    const D2D1_RECT_F& r = c.rect;
    if (r.right <= r.left || r.bottom <= r.top) return;

    if (c.kind == CtrlKind::Chip) {
      const bool isModeSeg = (c.id == kCtrlEditModeSmart || c.id == kCtrlEditModePickWm ||
                              c.id == kCtrlEditModeErase || c.id == kCtrlEditModeCrop);
      const float rad = isModeSeg ? (kRadiusCtrl - 1.5f) : 5.0f;
      D2D1_COLOR_F fg = g->theme.textSecondary;
      if (!c.enabled) {
        if (!isModeSeg) {
          fillRound(r, rad, g->theme.ctrlDisabled);
          strokeRound(r, rad, 1.0f, g->theme.divider);
        }
        fg = g->theme.textDisabled;
      } else if (c.checked) {
        D2D1_COLOR_F bg = c.down
                              ? g->theme.accentPressed
                              : lerpColor(g->theme.accentSubtle, g->theme.subtleHover,
                                          c.hoverAnim * 0.35f);
        fillRound(r, rad, bg);
        strokeRound(r, rad, 1.0f, c.down ? g->theme.accentPressed : g->theme.accent);
        fg = c.down ? g->theme.textOnAccent : g->theme.accent;
      } else if (isModeSeg) {
        if (c.hoverAnim > 0.005f || c.down) {
          D2D1_COLOR_F bg =
              c.down ? g->theme.subtlePressed
                     : lerpColor(D2D1::ColorF(0, 0, 0, 0), g->theme.subtleHover, c.hoverAnim);
          fillRound(r, rad, bg);
        }
        fg = c.hot ? g->theme.textPrimary : g->theme.textSecondary;
      } else {
        D2D1_COLOR_F bg = c.down ? g->theme.ctrlPressed
                                 : lerpColor(g->theme.ctrlFill, g->theme.ctrlHover, c.hoverAnim);
        fillRound(r, rad, bg);
        strokeRound(r, rad, 1.0f, g->theme.ctrlStroke);
        fg = c.hot ? g->theme.textPrimary : g->theme.textSecondary;
      }
      if (c.icon != IconKind::None && !c.label.empty()) {
        const float iconSz = 11.5f;
        const float iconGap = 4.5f;
        const float padX = 6.0f;
        const float tw = textWidth(c.label, g->fmtCaption);
        const float maxGroupW = std::max(0.0f, (r.right - r.left) - 2.0f * padX);
        const float groupW = std::min(maxGroupW, iconSz + iconGap + tw);
        const float startX = (r.left + r.right) * 0.5f - groupW * 0.5f;
        const float cyChip = (r.top + r.bottom) * 0.5f;
        drawIcon(c.icon, startX + iconSz * 0.5f, cyChip, iconSz, fg);
        drawText(c.label, g->fmtCaption,
                 D2D1::RectF(startX + iconSz + iconGap, r.top, r.right - padX, r.bottom), fg);
      } else {
        drawText(c.label, g->fmtCaptionWrapCenter, r, fg);
      }
      return;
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
      return;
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
      return;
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
      return;
    }

    D2D1_COLOR_F fill = g->theme.ctrlFill;
    D2D1_COLOR_F stroke = g->theme.ctrlStroke;
    D2D1_COLOR_F fg = c.enabled ? g->theme.textPrimary : g->theme.textDisabled;
    bool drawStroke = true;
    bool drawBottomBevel = false;

    if (c.id == kCtrlAdvancedToggle) {
      D2D1_COLOR_F rowBg =
          c.down ? g->theme.subtlePressed
                 : lerpColor(c.checked ? g->theme.cardFillSecondary : D2D1::ColorF(0, 0, 0, 0),
                             g->theme.subtleHover, c.hoverAnim);
      if (rowBg.a > 0.005f) fillRound(r, kRadiusCtrl, rowBg);
      strokeRound(r, kRadiusCtrl, 1.0f,
                  (c.checked || c.hot) ? g->theme.ctrlStroke : g->theme.divider);
      const D2D1_COLOR_F lblCol =
          c.hot ? g->theme.textPrimary : (c.checked ? g->theme.accent : g->theme.textSecondary);
      drawText(c.label, g->fmtCaption,
               D2D1::RectF(r.left + 10.0f, r.top, r.right - 26.0f, r.bottom), lblCol);
      const float chX = r.right - 15.0f;
      const float chY = (r.top + r.bottom) * 0.5f;
      if (c.checked) {
        setBrush(lblCol);
        g->dc->DrawLine(D2D1::Point2F(chX - 3.8f, chY + 2.0f),
                        D2D1::Point2F(chX, chY - 2.0f), g->brush, 1.3f, g->roundStroke);
        g->dc->DrawLine(D2D1::Point2F(chX, chY - 2.0f),
                        D2D1::Point2F(chX + 3.8f, chY + 2.0f), g->brush, 1.3f, g->roundStroke);
      } else {
        drawChevronDown(chX, chY, 9.0f, lblCol);
      }
      return;
    }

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
      drawBottomBevel = false;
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
      if (c.id == kCtrlEditToggle && !g->editBarOpen && g->imageCleanup.isActive()) {
        setBrush(g->theme.accent);
        g->dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(r.right - 5.5f, r.top + 5.5f), 3.0f, 3.0f),
                           g->brush);
      }
    } else {
      drawText(c.label, (r.bottom - r.top <= 28.0f) ? g->fmtCaptionWrapCenter : g->fmtBodyCenter, r,
               fg);
    }
  };

  for (int i = 0; i < (int)g->controls.size(); ++i) {
    if (!g->controls[i].inSidebarScroll) paintOne(i);
  }

  const D2D1_RECT_F& vp = g->layout.modelCardViewport;
  if (vp.bottom > vp.top) {
    g->dc->PushAxisAlignedClip(vp, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    for (int i = 0; i < (int)g->controls.size(); ++i) {
      const Ctrl& c = g->controls[i];
      if (!c.inSidebarScroll || !c.visible) continue;
      if (c.rect.bottom < vp.top || c.rect.top - 22.0f > vp.bottom) continue;
      paintOne(i);
    }
    g->dc->PopAxisAlignedClip();
  }

  // Slim Fluent vertical scrollbar for modelCard when the window is shorter than its content.
  g->sidebarThumbRect = D2D1::RectF(0, 0, 0, 0);
  if (g->sidebarMaxScrollY > 0.5f && vp.bottom > vp.top) {
    const float viewH = std::max(1.0f, vp.bottom - vp.top);
    const float trackTop = vp.top + 4.0f;
    const float trackH = std::max(1.0f, (vp.bottom - 4.0f) - trackTop);
    const float thumbH = std::max(28.0f, trackH * (viewH / (viewH + g->sidebarMaxScrollY)));
    const float thumbY =
        trackTop + (trackH - thumbH) * (g->sidebarScrollY / g->sidebarMaxScrollY);
    const float w = (g->sidebarThumbHot || g->sidebarThumbDown) ? 5.5f : 3.5f;
    const float cx = g->layout.modelCard.right - 5.5f;
    g->sidebarThumbRect = D2D1::RectF(cx - w * 0.5f, thumbY, cx + w * 0.5f, thumbY + thumbH);
    fillRound(g->sidebarThumbRect, w * 0.5f,
              (g->sidebarThumbHot || g->sidebarThumbDown) ? g->theme.scrollThumbHover
                                                          : g->theme.scrollThumb);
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

    {
      const float arY = (verCard.top + verCard.bottom) * 0.5f;
      setBrush(g->theme.textTertiary);
      g->dc->DrawLine(D2D1::Point2F(midX - 6.5f, arY), D2D1::Point2F(midX + 6.0f, arY), g->brush,
                      1.4f, g->roundStroke);
      g->dc->DrawLine(D2D1::Point2F(midX + 2.2f, arY - 3.8f), D2D1::Point2F(midX + 6.2f, arY),
                      g->brush, 1.4f, g->roundStroke);
      g->dc->DrawLine(D2D1::Point2F(midX + 2.2f, arY + 3.8f), D2D1::Point2F(midX + 6.2f, arY),
                      g->brush, 1.4f, g->roundStroke);
    }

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
      sub = L"正在连接 GitHub Releases 检查最新版本…";
    } else if (g->updatePhase == UpdateDialogPhase::UpToDate) {
      sub = L"当前运行的是最新正式版本，无需更新";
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
    setBrush(checkCol);
    g->dc->DrawLine(D2D1::Point2F(cx - 3.4f, cy + 0.2f), D2D1::Point2F(cx - 1.0f, cy + 2.7f),
                    g->brush, 1.5f, g->roundStroke);
    g->dc->DrawLine(D2D1::Point2F(cx - 1.0f, cy + 2.7f), D2D1::Point2F(cx + 3.6f, cy - 2.6f),
                    g->brush, 1.5f, g->roundStroke);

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
  g->dc->DrawLine(D2D1::Point2F(card.left + 1.0f, card.top + 35.0f),
                  D2D1::Point2F(card.right - 1.0f, card.top + 35.0f), g->brush, 1.0f);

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

bool hasOfflineModelsSelected();

void paintOfflineDialog() {
  if (!g->offlineDialogOpen) return;
  const D2D1_RECT_F& dlg = g->offlineDialogRect;
  const float headerH = 52.0f;
  const float footerH = 58.0f;

  paintModalSurface(dlg, g->offlineDialogCloseBtn, g->offlineDialogHot == kOffHitClose,
                    g->offlineDialogDown == kOffHitClose && g->offlineDialogHot == kOffHitClose,
                    footerH, 0.0f, headerH);

  D2D1_COLOR_F badgeFg = g->theme.accent;
  IconKind badgeIcon = IconKind::Export;
  const wchar_t* titleText = L"一键制作离线版";
  if (g->offlinePhase == OfflineDialogPhase::Running) {
    titleText = L"正在制作离线版";
  } else if (g->offlinePhase == OfflineDialogPhase::Done) {
    badgeFg = g->theme.successAccent;
    badgeIcon = IconKind::Check;
    titleText = L"离线版制作完成";
  } else if (g->offlinePhase == OfflineDialogPhase::Error) {
    badgeFg = g->theme.errorAccent;
    badgeIcon = IconKind::Info;
    titleText = L"离线版制作失败";
  }

  drawIcon(badgeIcon, dlg.left + 30.0f, dlg.top + headerH * 0.5f, 15.0f, badgeFg);
  drawText(titleText, g->fmtDialogTitle,
           D2D1::RectF(dlg.left + 46.0f, dlg.top, dlg.right - 48.0f, dlg.top + headerH),
           g->theme.textPrimary);

  const float padL = dlg.left + 22.0f;
  const float padR = dlg.right - 22.0f;

  // Runtime summary card
  const float infoH = (g->offlinePhase == OfflineDialogPhase::Config) ? 42.0f : 46.0f;
  const D2D1_RECT_F infoCard =
      D2D1::RectF(padL, dlg.top + headerH + 12.0f, padR, dlg.top + headerH + 12.0f + infoH);
  fillRound(infoCard, kRadiusInfoBar, g->theme.modalCardFill);
  strokeRound(infoCard, kRadiusInfoBar, 1.0f, g->theme.cardStroke);
  const std::wstring variantLabel = tr::variantDisplayName(tr::detectInstalledVariant(tr::exeDir()));
  drawText(L"当前程序 · v" APP_VERSION_W L" · " + variantLabel, g->fmtBodyStrong,
           D2D1::RectF(infoCard.left + 14.0f, infoCard.top + 4.0f, infoCard.right - 14.0f,
                       infoCard.top + 22.0f),
           g->theme.textPrimary);
  drawText(L"自由勾选任意模型，将自动下载缺失项并打包成拷走即用的绿色离线版", g->fmtCaption,
           D2D1::RectF(infoCard.left + 14.0f, infoCard.top + 22.0f, infoCard.right - 14.0f,
                       infoCard.bottom - 4.0f),
           g->theme.textTertiary);

  const bool hasSelected = hasOfflineModelsSelected();

  if (g->offlinePhase == OfflineDialogPhase::Config) {
    // Quick-select preset buttons row
    const wchar_t* quickLabels[kOffQuickCount] = {
        L"默认推荐", L"含 VLM", L"当前配置", L"仅本地已有", L"全选", L"清空",
    };
    for (int i = 0; i < kOffQuickCount; ++i) {
      const D2D1_RECT_F& qr = g->offlineQuickRects[i];
      const bool active = (g->offlineActiveQuick == i);
      const bool hot = (g->offlineDialogHot == kOffHitQuickBase + i);
      const bool down = hot && (g->offlineDialogDown == kOffHitQuickBase + i);
      fillRound(qr, kRadiusCtrl,
                active ? g->theme.accentSubtle
                       : (down ? g->theme.ctrlPressed
                               : (hot ? g->theme.ctrlHover : g->theme.ctrlFill)));
      strokeRound(qr, kRadiusCtrl, active ? 1.25f : 1.0f,
                  active ? g->theme.accent : g->theme.ctrlStroke);
      drawText(quickLabels[i], g->fmtCaptionWrapCenter, qr,
               active ? g->theme.accent : g->theme.textPrimary);
    }

    // Scrollable grouped model checklist
    const wchar_t* groupTitles[kOffGroupCount] = {
        L"表格结构模型", L"文本检测模型", L"文本识别模型", L"表格辅助模型", L"多模态大模型 (VLM)",
    };
    const D2D1_RECT_F& vp = g->offlineModelViewport;
    g->dc->PushAxisAlignedClip(vp, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    for (int grp = 0; grp < kOffGroupCount; ++grp) {
      const D2D1_RECT_F& gr = g->offlineGroupHeaderRects[grp];
      if (gr.bottom > gr.top && gr.bottom >= vp.top && gr.top <= vp.bottom) {
        int grpTotal = 0;
        int grpSel = 0;
        for (size_t i = 0; i < g->offlineModelItems.size(); ++i) {
          if (static_cast<int>(g->offlineModelItems[i].group) != grp) continue;
          ++grpTotal;
          if (i < g->offlineModelChecked.size() && g->offlineModelChecked[i]) ++grpSel;
        }
        const std::wstring grpTitle = std::wstring(groupTitles[grp]) + L"  (" +
                                      std::to_wstring(grpSel) + L"/" + std::to_wstring(grpTotal) +
                                      L")";
        drawText(grpTitle, g->fmtSection, gr, g->theme.textSecondary);
      }

      for (size_t i = 0; i < g->offlineModelItems.size(); ++i) {
        const auto& item = g->offlineModelItems[i];
        if (static_cast<int>(item.group) != grp) continue;
        if (i >= g->offlineModelRowRects.size()) continue;
        const D2D1_RECT_F& r = g->offlineModelRowRects[i];
        if (r.bottom < vp.top || r.top > vp.bottom) continue;

        const bool checked = (i < g->offlineModelChecked.size() && g->offlineModelChecked[i]);
        const bool hot = (g->offlineDialogHot == kOffHitModelBase + static_cast<int>(i));
        const bool down = hot && (g->offlineDialogDown == kOffHitModelBase + static_cast<int>(i));

        fillRound(r, kRadiusCtrl,
                  checked ? g->theme.accentSubtle
                          : (down ? g->theme.ctrlPressed
                                  : (hot ? g->theme.ctrlHover : g->theme.modalCardFill)));
        strokeRound(r, kRadiusCtrl, checked ? 1.25f : 1.0f,
                    checked ? g->theme.accent : g->theme.cardStroke);

        // Checkbox (16x16 rounded square)
        const float cbSize = 15.0f;
        const float cbL = r.left + 12.0f;
        const float cbT = (r.top + r.bottom - cbSize) * 0.5f;
        const D2D1_RECT_F cbRect = D2D1::RectF(cbL, cbT, cbL + cbSize, cbT + cbSize);
        if (checked) {
          fillRound(cbRect, 3.5f, g->theme.accent);
          setBrush(g->theme.textOnAccent);
          const float cx = cbL + cbSize * 0.5f;
          const float cy = cbT + cbSize * 0.5f;
          g->dc->DrawLine(D2D1::Point2F(cx - 3.8f, cy + 0.2f), D2D1::Point2F(cx - 1.1f, cy + 3.0f),
                          g->brush, 1.8f);
          g->dc->DrawLine(D2D1::Point2F(cx - 1.1f, cy + 3.0f), D2D1::Point2F(cx + 4.0f, cy - 2.8f),
                          g->brush, 1.8f);
        } else {
          fillRound(cbRect, 3.5f, g->theme.ctrlFill);
          strokeRound(cbRect, 3.5f, 1.2f, hot ? g->theme.textSecondary : g->theme.ctrlStroke);
        }

        // Right-side size text + readiness badge
        const float sizeW = 62.0f;
        const float badgeW = 48.0f;
        const float sizeL = r.right - 10.0f - sizeW;
        const float badgeL = sizeL - 6.0f - badgeW;
        const float badgeT = (r.top + r.bottom - 18.0f) * 0.5f;
        const D2D1_RECT_F badgeRect = D2D1::RectF(badgeL, badgeT, badgeL + badgeW, badgeT + 18.0f);
        if (item.ready) {
          fillRound(badgeRect, 4.0f, g->theme.successBg);
          drawText(L"已就绪", g->fmtCaptionWrapCenter, badgeRect, g->theme.successAccent);
        } else {
          fillRound(badgeRect, 4.0f, g->theme.warnBg);
          drawText(L"需下载", g->fmtCaptionWrapCenter, badgeRect, g->theme.warnAccent);
        }

        drawText(tr::formatOfflineBytes(item.bytes), g->fmtCaptionWrapCenter,
                 D2D1::RectF(sizeL, r.top, r.right - 10.0f, r.bottom), g->theme.textSecondary);

        // Model label
        drawText(item.label, checked ? g->fmtBodyStrong : g->fmtBody,
                 D2D1::RectF(cbL + cbSize + 10.0f, r.top, badgeL - 8.0f, r.bottom),
                 checked ? g->theme.textPrimary : g->theme.textSecondary);
      }
    }
    g->dc->PopAxisAlignedClip();

    // Scrollbar thumb
    if (g->offlineModelMaxScrollY > 0.5f && vp.bottom > vp.top) {
      const float vpH = std::max(1.0f, vp.bottom - vp.top);
      const float totalH = vpH + g->offlineModelMaxScrollY;
      const float thumbH = std::max(26.0f, vpH * (vpH / totalH));
      const float frac = g->offlineModelScrollY / g->offlineModelMaxScrollY;
      const float thumbY = vp.top + frac * (vpH - thumbH);
      D2D1_RECT_F thumbRect = D2D1::RectF(padR - 4.0f, thumbY, padR, thumbY + thumbH);
      fillRound(thumbRect, 2.0f, g->theme.scrollThumb);
    }

    // Live summary bar above format card
    const float fmtCardBot = dlg.bottom - footerH - 10.0f;
    const float fmtCardTop = fmtCardBot - 48.0f;
    const D2D1_RECT_F sumRect = D2D1::RectF(padL + 2.0f, fmtCardTop - 28.0f, padR, fmtCardTop - 4.0f);
    const std::wstring& sumText = g->offlineCurrentPlan.summaryText;
    drawText(sumText.empty() ? L"正在计算模型信息…" : sumText,
             hasSelected ? g->fmtCaption : g->fmtBodyStrong, sumRect,
             hasSelected ? g->theme.textSecondary : g->theme.warnAccent);

    // Output format segmented card
    const D2D1_RECT_F fmtCard = D2D1::RectF(padL, fmtCardTop, padR, fmtCardBot);
    fillRound(fmtCard, kRadiusInfoBar, g->theme.modalCardFill);
    strokeRound(fmtCard, kRadiusInfoBar, 1.0f, g->theme.cardStroke);

    const float trackL = g->offlineFormatSegRects[0].left - 3.0f;
    const float trackR = g->offlineFormatSegRects[1].right + 3.0f;
    const D2D1_RECT_F track = D2D1::RectF(trackL, g->offlineFormatSegRects[0].top - 2.0f, trackR,
                                          g->offlineFormatSegRects[0].bottom + 2.0f);
    drawText(L"输出形式", g->fmtBodyStrong,
             D2D1::RectF(fmtCard.left + 14.0f, fmtCard.top + 6.0f, trackL - 10.0f,
                         fmtCard.top + 24.0f),
             g->theme.textPrimary);
    drawText(L"大体积模型采用零压缩直存，打包极快", g->fmtCaption,
             D2D1::RectF(fmtCard.left + 14.0f, fmtCard.top + 24.0f, trackL - 10.0f,
                         fmtCard.bottom - 5.0f),
             g->theme.textTertiary);
    fillRound(track, kRadiusCtrl, g->theme.segTrackFill);
    strokeRound(track, kRadiusCtrl, 1.0f, g->theme.cardStroke);

    const wchar_t* fmtLabels[2] = {L"ZIP 压缩包", L"免解压文件夹"};
    const int curFmt = static_cast<int>(g->offlineFormat);
    for (int k = 0; k < 2; ++k) {
      const bool sel = (curFmt == k);
      const bool hot = (g->offlineDialogHot == kOffHitFormatBase + k);
      const bool down = hot && (g->offlineDialogDown == kOffHitFormatBase + k);
      if (sel) {
        fillRound(g->offlineFormatSegRects[k], kRadiusCtrl - 1.5f,
                  down ? g->theme.accentPressed : g->theme.accentSubtle);
        strokeRound(g->offlineFormatSegRects[k], kRadiusCtrl - 1.5f, 1.0f,
                    down ? g->theme.accentPressed : g->theme.accent);
        drawText(fmtLabels[k], g->fmtCaptionWrapCenter, g->offlineFormatSegRects[k],
                 down ? g->theme.textOnAccent : g->theme.accent);
      } else {
        if (hot) {
          fillRound(g->offlineFormatSegRects[k], kRadiusCtrl - 1.5f,
                    down ? g->theme.subtlePressed : g->theme.subtleHover);
        }
        drawText(fmtLabels[k], g->fmtCaptionWrapCenter, g->offlineFormatSegRects[k],
                 hot ? g->theme.textPrimary : g->theme.textSecondary);
      }
    }
  } else if (g->offlinePhase == OfflineDialogPhase::Running) {
    const float bodyT = infoCard.bottom + 20.0f;
    const bool cancelling = g->offlineCancel.load();
    const bool isIndet = cancelling || g->offlineProgressPct < 0;
    const std::wstring stage =
        cancelling ? L"正在取消并清理临时文件…"
                   : (g->offlineProgressStage.empty() ? L"正在准备离线版…" : g->offlineProgressStage);
    drawText(stage, g->fmtBody, D2D1::RectF(padL, bodyT, padR - 52.0f, bodyT + 22.0f),
             cancelling ? g->theme.warnAccent : g->theme.textPrimary);
    if (!isIndet) {
      wchar_t pctBuf[16]{};
      swprintf_s(pctBuf, L"%d%%", std::clamp(g->offlineProgressPct, 0, 100));
      drawText(pctBuf, g->fmtBodyCenter, D2D1::RectF(padR - 48.0f, bodyT, padR, bodyT + 22.0f),
               g->theme.accent);
    }

    // Progress bar
    const float barY = bodyT + 30.0f;
    const float barH = 6.0f;
    const float barW = std::max(1.0f, padR - padL);
    fillRound(D2D1::RectF(padL, barY, padR, barY + barH), barH * 0.5f, g->theme.segTrackFill);
    const D2D1_COLOR_F fillCol = cancelling ? g->theme.warnAccent : g->theme.accent;
    if (isIndet) {
      const float segW = barW * 0.30f;
      const float t = std::fmod(g->offlineSpinPhase / 360.0f, 1.0f);
      const float x1 = padL + (barW + segW) * t - segW;
      const float cx1 = std::max(padL, x1);
      const float cx2 = std::min(padR, x1 + segW);
      if (cx2 > cx1 + 1.0f) {
        fillRound(D2D1::RectF(cx1, barY, cx2, barY + barH), barH * 0.5f, fillCol);
      }
    } else {
      const float w = barW * std::clamp(g->animOfflineProgressPct / 100.0f, 0.0f, 1.0f);
      if (w > 1.0f) {
        fillRound(D2D1::RectF(padL, barY, padL + w, barY + barH), barH * 0.5f, fillCol);
      }
    }

    drawText(L"目标路径：" + g->offlineOutputPath, g->fmtCaption,
             D2D1::RectF(padL, barY + 18.0f, padR, barY + 56.0f), g->theme.textTertiary);
  } else if (g->offlinePhase == OfflineDialogPhase::Done) {
    const float bodyT = infoCard.bottom + 16.0f;
    const std::wstring meta =
        L"共打包 " + std::to_wstring(g->offlineFileCount) + L" 个文件 · " +
        tr::formatOfflineBytes(g->offlineOutputBytes);
    drawText(meta, g->fmtBodyStrong, D2D1::RectF(padL, bodyT, padR, bodyT + 22.0f),
             g->theme.successAccent);
    drawText(L"保存位置：" + g->offlineOutputPath, g->fmtCaption,
             D2D1::RectF(padL, bodyT + 26.0f, padR, bodyT + 64.0f), g->theme.textPrimary);
    drawText(L"已写入离线配置（关闭自动检查更新、默认本地模型），拷到内网电脑解压即可运行。",
             g->fmtCaption, D2D1::RectF(padL, bodyT + 66.0f, padR, dlg.bottom - footerH - 8.0f),
             g->theme.textTertiary);
  } else {
    const float bodyT = infoCard.bottom + 16.0f;
    const std::wstring err =
        g->offlineErrorMessage.empty() ? L"制作离线版失败，请检查网络或磁盘空间。"
                                       : g->offlineErrorMessage;
    drawText(err, g->fmtCellWrap, D2D1::RectF(padL, bodyT, padR, dlg.bottom - footerH - 12.0f),
             g->theme.errorAccent);
  }

  const wchar_t* priLabel = L"选择位置并制作";
  const wchar_t* secLabel = L"取消";
  bool priAccent = true;
  if (g->offlinePhase == OfflineDialogPhase::Running) {
    priLabel = g->offlineCancel.load() ? L"正在取消…" : L"取消制作";
    priAccent = false;
  } else if (g->offlinePhase == OfflineDialogPhase::Done) {
    priLabel = L"打开所在位置";
    secLabel = L"关闭";
  } else if (g->offlinePhase == OfflineDialogPhase::Error) {
    priLabel = L"返回修改";
    secLabel = L"关闭";
  }

  if (g->offlineDialogSecondaryBtn.right > g->offlineDialogSecondaryBtn.left) {
    paintModalButton(g->offlineDialogSecondaryBtn, secLabel, false,
                     g->offlineDialogHot == kOffHitSecondary,
                     g->offlineDialogDown == kOffHitSecondary &&
                         g->offlineDialogHot == kOffHitSecondary);
  }
  if (g->offlinePhase == OfflineDialogPhase::Config && !hasSelected) {
    fillRound(g->offlineDialogPrimaryBtn, kRadiusCtrl, g->theme.ctrlDisabled);
    strokeRound(g->offlineDialogPrimaryBtn, kRadiusCtrl, 1.0f, g->theme.cardStroke);
    drawText(priLabel, g->fmtBodyCenter, g->offlineDialogPrimaryBtn, g->theme.textTertiary);
  } else {
    paintModalButton(g->offlineDialogPrimaryBtn, priLabel, priAccent,
                     g->offlineDialogHot == kOffHitPrimary,
                     g->offlineDialogDown == kOffHitPrimary &&
                         g->offlineDialogHot == kOffHitPrimary);
  }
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

  // Reusable SettingsCard with N-way segmented control matching the main page's chip motif.
  auto paintSegmentedCard = [&](const D2D1_RECT_F& card, const D2D1_RECT_F* segs, int hitBase,
                                const wchar_t* title, const wchar_t* subtitle,
                                const wchar_t* const* labels, int selectedIdx, int count = 3) {
    fillRound(card, kRadiusInfoBar, g->theme.modalCardFill);
    strokeRound(card, kRadiusInfoBar, 1.0f, g->theme.cardStroke);

    const float trackL = segs[0].left - 3.0f;
    const float trackR = segs[count - 1].right + 3.0f;
    const D2D1_RECT_F track =
        D2D1::RectF(trackL, segs[0].top - 2.0f, trackR, segs[0].bottom + 2.0f);

    drawText(title, g->fmtBodyStrong,
             D2D1::RectF(card.left + 14.0f, card.top + 8.0f, trackL - 12.0f, card.top + 28.0f),
             g->theme.textPrimary);
    drawText(subtitle, g->fmtCaption,
             D2D1::RectF(card.left + 14.0f, card.top + 29.0f, trackL - 12.0f, card.bottom - 6.0f),
             g->theme.textTertiary);

    fillRound(track, kRadiusCtrl, g->theme.segTrackFill);
    strokeRound(track, kRadiusCtrl, 1.0f, g->theme.cardStroke);

    for (int k = 0; k < count; ++k) {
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
    {
      const wchar_t* bgTitle = L"后台快捷识别默认动作：弹出导出窗口";
      const wchar_t* bgSub =
          L"全局快捷键或托盘发起识别完成后弹出导出选择器（点击循环切换：弹窗 / 自动复制 / 自动写入 WPS）";
      if (g->backgroundAction == kBgActionCopyTsv) {
        bgTitle = L"后台快捷识别默认动作：自动复制 (TSV)";
        bgSub = L"后台识别完成后静默复制到剪贴板并悬浮提示（点击切换为自动写入 WPS）";
      } else if (g->backgroundAction == kBgActionSendToWps) {
        bgTitle = L"后台快捷识别默认动作：自动写入 WPS";
        bgSub = L"后台识别完成后直接写入当前打开的 WPS 表格（点击切换为弹出导出窗口）";
      }
      paintToggleCard(g->settingsAutoCopyBackgroundRect, kSetHitAutoCopyTsvBackground, bgTitle,
                      bgSub, g->backgroundAction != kBgActionPopup);
    }
    paintToggleCard(g->settingsAutoRecognizeRect, kSetHitAutoRecognize, L"导入文件后自动识别",
                    L"粘贴截图、拖入或打开图片或 PDF 后立即开始识别，无需再点开始识别",
                    g->autoRecognize);

    drawText(L"XLSX 导出", g->fmtSection,
             D2D1::RectF(contentL, T + 294.0f, contentR, T + 314.0f), g->theme.textPrimary);
    paintToggleCard(g->settingsXlsxSmartRect, kSetHitXlsxSmartTypes, L"智能识别数值与日期类型",
                    L"自动按数值写入数字/百分比/货币(¥/$/€)/会计负数与日期，保留前导零与长编号",
                    g->xlsxSmartTypes);
    paintToggleCard(g->settingsXlsxStyleRect, kSetHitXlsxVisualStyle, L"还原原图表格视觉样式",
                    L"采样原图底色、字体色、粗体、三线/斜线边框、对齐换行，并冻结表头与适配打印",
                    g->xlsxVisualStyle);
    paintToggleCard(g->settingsXlsxSumsRect, kSetHitXlsxVerifySums, L"财务合计勾稽校验 (=SUM)",
                    L"合计/小计行自动核验上方数值：一致写入 =SUM 公式，不一致标红提醒人工核对",
                    g->xlsxVerifySums);
  } else if (g->settingsTab == kSettingsTabEnhance) {
    drawText(L"图像增强", g->fmtDialogTitle,
             D2D1::RectF(contentL, T + 14.0f, R - 48.0f, T + 42.0f), g->theme.textPrimary);
    drawText(L"可在主界面选择智能自动或预设模板；切换下方任一单项将自动进入自定义模式（腾讯云模式不适用）。",
             g->fmtCaption, D2D1::RectF(contentL, T + 44.0f, contentR, T + 62.0f),
             g->theme.textTertiary);

    const D2D1_RECT_F& vp = g->settingsEnhanceViewport;
    g->dc->PushAxisAlignedClip(vp, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    for (int grp = 0; grp < kEnhanceGroupCount; ++grp) {
      const D2D1_RECT_F& gr = g->settingsEnhanceGroupRects[grp];
      if (gr.bottom >= vp.top && gr.top <= vp.bottom) {
        drawText(kEnhanceGroupTitles[grp], g->fmtSection, gr, g->theme.textPrimary);
      }
      for (int i = 0; i < kEnhanceItemCount; ++i) {
        if (kEnhanceItems[i].group != grp) continue;
        const D2D1_RECT_F& cr = g->settingsEnhanceRects[i];
        if (cr.bottom < vp.top || cr.top > vp.bottom) continue;
        paintToggleCard(cr, kSetHitEnhanceBase + i, kEnhanceItems[i].title,
                        kEnhanceItems[i].subtitle, g->enhance.*(kEnhanceItems[i].field));
      }
    }
    if (g->settingsWatermarkFilterRect.bottom >= vp.top &&
        g->settingsWatermarkFilterRect.top <= vp.bottom) {
      const bool hasWmFilter = !g->watermarkTextFilter.empty();
      const std::wstring wmSub =
          hasWmFilter
              ? (L"当前规则：" + utf8ToWide(g->watermarkTextFilter) + L"（点击修改或清空）")
              : L"识别后自动从单元格剔除指定水印词（逗号分隔，支持 /正则/，点击配置）";
      paintToggleCard(g->settingsWatermarkFilterRect, kSetHitWatermarkTextFilter,
                      L"自定义水印文字过滤", wmSub.c_str(), hasWmFilter);
    }
    g->dc->PopAxisAlignedClip();

    if (g->settingsEnhanceMaxScrollY > 0.5f && vp.bottom > vp.top) {
      const float vpH = std::max(1.0f, vp.bottom - vp.top);
      const float totalH = vpH + g->settingsEnhanceMaxScrollY;
      const float thumbH = std::max(28.0f, vpH * (vpH / totalH));
      const float frac = g->settingsEnhanceScrollY / g->settingsEnhanceMaxScrollY;
      const float thumbY = vp.top + frac * (vpH - thumbH);
      D2D1_RECT_F thumbRect = D2D1::RectF(contentR - 1.5f, thumbY, contentR + 2.5f, thumbY + thumbH);
      fillRound(thumbRect, 2.0f, g->theme.scrollThumb);
    }
  } else if (g->settingsTab == kSettingsTabPdf) {
    drawText(L"PDF 文档", g->fmtDialogTitle,
             D2D1::RectF(contentL, T + 14.0f, R - 48.0f, T + 42.0f), g->theme.textPrimary);
    drawText(L"配置 PDF 文本提取、高分辨率渲染、2D 分块检测与极小字局部超采样。",
             g->fmtCaption, D2D1::RectF(contentL, T + 44.0f, contentR, T + 62.0f),
             g->theme.textTertiary);

    const D2D1_RECT_F vp = g->settingsPdfViewport;
    g->dc->PushAxisAlignedClip(vp, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    drawText(L"提取与合并", g->fmtSection, g->settingsPdfSecRects[0], g->theme.textPrimary);
    paintToggleCard(g->settingsPdfTextLayerRect, kSetHitPdfTextLayer, L"优先使用电子 PDF 文本层",
                    L"电子版 PDF 直接提取原生文本层（还原全角符号与换行）；关闭则强制渲染后 OCR",
                    g->pdfOpts.textLayer);
    paintToggleCard(g->settingsPdfMergeRect, kSetHitPdfMergePages, L"自动跨页合并续表",
                    L"识别多页 PDF 时自动拼接连续页面上的同结构表格并去除重复表头",
                    g->pdfOpts.mergePages);
    paintToggleCard(g->settingsPdfStripNoiseRect, kSetHitPdfStripNoise, L"合并时过滤页眉页脚噪点",
                    L"跨页合并时自动过滤页码、打印时间戳等非表格页眉页脚行",
                    g->pdfOpts.stripPageNoise);

    drawText(L"渲染与高精度泛化", g->fmtSection, g->settingsPdfSecRects[1], g->theme.textPrimary);
    const int dpiSegIdx = pdfDpiToSegIndex(g->pdfOpts.dpi);
    const std::wstring customDpiLabel =
        (dpiSegIdx == 4) ? (std::to_wstring(g->pdfOpts.dpi) + L" DPI") : L"自定义";
    const wchar_t* dpiLabels[5] = {L"150", L"200", L"300", L"600", customDpiLabel.c_str()};
    std::wstring dpiSub =
        L"支持 72～600 DPI 自由设定；A4 常规推荐 200，A3/密表推荐 300，极小字可设 450～600";
    if (g->pdfDoc && g->pdfDoc->isOpen()) {
      double pw = 0.0, ph = 0.0;
      if (g->pdfDoc->getPageSizePt(g->pdfCurrentPage, &pw, &ph)) {
        const tr::PdfRenderPlan plan =
            tr::computePdfRenderPlan(pw, ph, g->pdfOpts.dpi, g->pdfOpts.maxLongEdgePx);
        wchar_t buf[160]{};
        std::swprintf(buf, 160, L"当前页预计渲染 %d×%d px（有效 %d DPI，约 %.0f MB 峰值位图）",
                      plan.dstW, plan.dstH, plan.effectiveDpi, std::max(1.0, plan.estRamMb));
        dpiSub = buf;
      }
    }
    paintSegmentedCard(g->settingsPdfDpiCardRect, g->settingsPdfDpiSegRects, kSetHitPdfDpiBase,
                       L"扫描件渲染分辨率 (DPI)", dpiSub.c_str(), dpiLabels, dpiSegIdx, 5);

    const int edgeSegIdx = pdfMaxEdgeToSegIndex(g->pdfOpts.maxLongEdgePx);
    const std::wstring customEdgeLabel =
        (edgeSegIdx == 4) ? std::to_wstring(g->pdfOpts.maxLongEdgePx) : L"自定义";
    const wchar_t* edgeLabels[5] = {L"自动", L"3200", L"5400", L"7200", customEdgeLabel.c_str()};
    paintSegmentedCard(
        g->settingsPdfMaxEdgeCardRect, g->settingsPdfMaxEdgeSegRects, kSetHitPdfMaxEdgeBase,
        L"最大长边像素上限 (px)",
        L"自动模式跟随 DPI 与 64MP 内存安全预算，不再强制压扁 A4/A3 高 DPI 页面", edgeLabels,
        edgeSegIdx, 5);

    const wchar_t* tilingLabels[3] = {L"自动", L"强制", L"关闭"};
    paintSegmentedCard(g->settingsPdfTilingCardRect, g->settingsPdfTilingSegRects,
                       kSetHitPdfTilingBase, L"高分辨率 2D 分块检测",
                       L"大图/密表动态切片近 1:1 跑 DBNet（最多 8×8 块），防止小字被缩放漏检",
                       tilingLabels, static_cast<int>(g->pdfOpts.detTiling), 3);

    paintToggleCard(g->settingsPdfRoiSupersampleRect, kSetHitPdfRoiSupersample,
                    L"极小字局部 600 DPI 超采样",
                    L"仅对字高过小或低置信度文本框回 PDF 矢量按 600 DPI 局部重渲再识别，兼顾精度与速度",
                    g->pdfOpts.roiSupersample);

    g->dc->PopAxisAlignedClip();

    if (g->settingsPdfMaxScrollY > 0.5f && vp.bottom > vp.top) {
      const float vpH = std::max(1.0f, vp.bottom - vp.top);
      const float totalH = vpH + g->settingsPdfMaxScrollY;
      const float thumbH = std::max(28.0f, vpH * (vpH / totalH));
      const float frac = g->settingsPdfScrollY / g->settingsPdfMaxScrollY;
      const float thumbY = vp.top + frac * (vpH - thumbH);
      D2D1_RECT_F thumbRect = D2D1::RectF(contentR - 1.5f, thumbY, contentR + 2.5f, thumbY + thumbH);
      fillRound(thumbRect, 2.0f, g->theme.scrollThumb);
    }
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
    drawText(L"常规", g->fmtDialogTitle, D2D1::RectF(contentL, T + 12.0f, R - 48.0f, T + 38.0f),
             g->theme.textPrimary);
    drawText(L"管理窗口行为、主题、图片交互、模型缓存、更新检查与离线便携版打包。", g->fmtCaption,
             D2D1::RectF(contentL, T + 40.0f, contentR, T + 58.0f), g->theme.textTertiary);

    const D2D1_RECT_F& vp = g->settingsGeneralViewport;
    g->dc->PushAxisAlignedClip(vp, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

    drawText(L"窗口与交互", g->fmtSection, g->settingsGeneralSecRects[0], g->theme.textPrimary);
    const wchar_t* closeLabels[3] = {L"每次询问", L"最小化托盘", L"直接退出"};
    paintSegmentedCard(g->settingsCloseCardRect, g->settingsCloseSegRects, kSetHitCloseActionBase,
                       L"点击关闭按钮时", L"控制关闭主窗口时的默认行为", closeLabels,
                       g->closeAction, 3);
    const wchar_t* themeLabels[3] = {L"跟随系统", L"浅色", L"深色"};
    paintSegmentedCard(g->settingsThemeCardRect, g->settingsThemeSegRects, kSetHitThemeModeBase,
                       L"界面主题", L"立即生效，并同步标题栏与 Mica 背景", themeLabels,
                       g->themeMode, 3);
    const wchar_t* wheelLabels[2] = {L"文档模式", L"画布模式"};
    const wchar_t* wheelSub =
        (g->previewWheelMode == kPreviewWheelDocument)
            ? L"滚轮上下滚动，Ctrl + 滚轮缩放（与表格一致）"
            : L"滚轮直接光标缩放，Alt + 滚轮滚动，缩小时吸附适应";
    paintSegmentedCard(g->settingsPreviewWheelCardRect, g->settingsPreviewWheelSegRects,
                       kSetHitPreviewWheelBase, L"图片预览滚轮", wheelSub, wheelLabels,
                       g->previewWheelMode, 2);

    drawText(L"性能与更新", g->fmtSection, g->settingsGeneralSecRects[1], g->theme.textPrimary);
    const wchar_t* cacheLabels[3] = {L"立即释放", L"5 分钟", L"常驻内存"};
    paintSegmentedCard(g->settingsCacheCardRect, g->settingsCacheSegRects, kSetHitCachePolicyBase,
                       L"本地模型缓存策略", L"控制识别完成后本地模型在内存中的保留时长",
                       cacheLabels, g->modelCachePolicy, 3);
    paintToggleCard(g->settingsAutoUpdateRect, kSetHitAutoCheckUpdate, L"启动时自动检查更新",
                    L"启动后检查新版本并弹窗提醒（不自动下载安装包）", g->autoCheckUpdate);
    paintToggleCard(g->settingsNotifyBgRect, kSetHitNotifyWhenBackground, L"后台任务系统通知",
                    L"窗口未在前台显示时，任务开始、完成或失败均发送系统通知",
                    g->notifyWhenBackground);

    drawText(L"离线部署", g->fmtSection, g->settingsGeneralSecRects[2], g->theme.textPrimary);
    {
      const D2D1_RECT_F& cr = g->settingsOfflineCardRect;
      const bool hot = (g->settingsHot == kSetHitOfflineExport);
      const bool down = hot && (g->settingsDown == kSetHitOfflineExport);
      fillRound(cr, kRadiusInfoBar, g->theme.modalCardFill);
      strokeRound(cr, kRadiusInfoBar, 1.0f, g->theme.cardStroke);
      drawText(L"一键制作离线版", g->fmtBodyStrong,
               D2D1::RectF(cr.left + 14.0f, cr.top + 8.0f, g->settingsOfflineBtnRect.left - 12.0f,
                           cr.top + 28.0f),
               g->theme.textPrimary);
      drawText(L"打包当前程序与所选本地模型为 .zip 或免解压目录，拷到内网即用", g->fmtCaption,
               D2D1::RectF(cr.left + 14.0f, cr.top + 29.0f, g->settingsOfflineBtnRect.left - 12.0f,
                           cr.bottom - 6.0f),
               g->theme.textTertiary);
      paintModalButton(g->settingsOfflineBtnRect,
                       g->offlineRunning ? L"查看进度…" : L"制作离线版…", true, hot, down);
    }

    g->dc->PopAxisAlignedClip();

    if (g->settingsGeneralMaxScrollY > 0.5f && vp.bottom > vp.top) {
      const float vpH = std::max(1.0f, vp.bottom - vp.top);
      const float totalH = vpH + g->settingsGeneralMaxScrollY;
      const float thumbH = std::max(28.0f, vpH * (vpH / totalH));
      const float frac = g->settingsGeneralScrollY / g->settingsGeneralMaxScrollY;
      const float thumbY = vp.top + frac * (vpH - thumbH);
      D2D1_RECT_F thumbRect = D2D1::RectF(contentR - 1.5f, thumbY, contentR + 2.5f, thumbY + thumbH);
      fillRound(thumbRect, 2.0f, g->theme.scrollThumb);
    }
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
  if (g->closeDialogOpen || g->updateDialogOpen || g->offlineDialogOpen || g->settingsOpen || g->inputModal.open ||
      g->openCombo >= 0)
    return;
  if (g->hotCtrl < 0 || g->hotCtrl >= (int)g->controls.size()) return;
  const Ctrl& c = g->controls[g->hotCtrl];
  if (!c.visible || c.tooltip.empty() || !g->dwrite || !g->fmtCaption) return;

  const float padX = 10.0f;
  const float padY = 6.0f;
  const float maxTextW = std::min(320.0f, std::max(160.0f, g->clientDip.width - 16.0f - 2.0f * padX));
  IDWriteTextLayout* layout = nullptr;
  g->dwrite->CreateTextLayout(c.tooltip.c_str(), (UINT32)c.tooltip.size(), g->fmtCaption, maxTextW,
                              240.0f, &layout);
  if (!layout) return;
  layout->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
  layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
  layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
  DWRITE_TEXT_METRICS tm{};
  layout->GetMetrics(&tm);

  const float tipW = std::ceil(std::min(maxTextW, tm.widthIncludingTrailingWhitespace)) + 2.0f * padX;
  const float tipH = std::max(26.0f, std::ceil(tm.height) + 2.0f * padY);
  const float cx = (c.rect.left + c.rect.right) * 0.5f;
  const float left =
      std::clamp(cx - tipW * 0.5f, 8.0f, std::max(8.0f, g->clientDip.width - tipW - 8.0f));
  float top = c.rect.bottom + 6.0f;
  if (top + tipH > g->clientDip.height - 8.0f) top = c.rect.top - tipH - 6.0f;
  top = std::max(8.0f, top);
  const D2D1_RECT_F tr = D2D1::RectF(left, top, left + tipW, top + tipH);

  fillRound(D2D1::RectF(tr.left - 1.0f, tr.top + 2.0f, tr.right + 1.0f, tr.bottom + 3.0f), 7.0f,
            rgba(0, 0, 0, g->dark ? 0.30f : 0.12f));
  fillRound(tr, kRadiusCtrl, g->theme.flyoutFill);
  strokeRound(tr, kRadiusCtrl, 1.0f, g->theme.flyoutStroke);
  setBrush(g->theme.textPrimary);
  const float textY = tr.top + std::max(padY, (tipH - tm.height) * 0.5f);
  g->dc->DrawTextLayout(D2D1::Point2F(tr.left + padX, textY), layout, g->brush);
  release(layout);
}

void paint() {
  createDeviceResources();
  createTextFormats();
  if (!g->dc || !g->dcompDevice) return;
  if (g->needReloadPreviewAfterDeviceReset) {
    reloadPreviewAfterDeviceReset();
  }

  RECT rc{};
  GetClientRect(g->hwnd, &rc);
  UINT pxW = (UINT)std::max<LONG>(1, rc.right - rc.left);
  UINT pxH = (UINT)std::max<LONG>(1, rc.bottom - rc.top);
  float scale = g->dpi / 96.0f;
  g->clientDip = D2D1::SizeF(pxW / scale, pxH / scale);
  layoutModals();  // keep modal geometry in sync with the actual draw size

  resizeSurface(pxW, pxH);
  if (!g->swapChain || !g->backBufferBmp) {
    if (!g->d3dDevice && g->consecutivePaintFailures < 3) {
      ++g->consecutivePaintFailures;
      InvalidateRect(g->hwnd, nullptr, FALSE);
    }
    return;
  }

  g->dc->SetTarget(g->backBufferBmp);
  g->dc->SetDpi(g->dpi, g->dpi);
  g->dc->BeginDraw();
  g->dc->SetTransform(D2D1::Matrix3x2F::Identity());

  g->dc->Clear(g->micaActive ? D2D1::ColorF(0, 0, 0, 0) : g->theme.windowFallback);

  paintTitleBar();
  paintSidebarSurface();
  paintInfoBar();
  paintPreviewCard();
  if (!(!g->imagePath.empty() && (g->editBarOpen || g->layoutBarOpen))) {
    paintSplitter();
    paintTableCard();
  }
  paintControls();
  paintComboPopup();
  paintTooltip();
  paintCloseDialog();
  paintUpdateDialog();
  paintOfflineDialog();
  paintSettings();
  paintInputModal();

  HRESULT hr = g->dc->EndDraw();
  g->dc->SetTarget(nullptr);
  if (FAILED(hr)) {
    ++g->consecutivePaintFailures;
    discardDeviceResources("end_draw_failed", hr, true);
    if (g->consecutivePaintFailures <= 3) {
      InvalidateRect(g->hwnd, nullptr, FALSE);
    }
    return;
  }
  HRESULT presentHr = g->swapChain->Present(0, 0);
  if (FAILED(presentHr) && presentHr != DXGI_STATUS_OCCLUDED) {
    ++g->consecutivePaintFailures;
    discardDeviceResources("present_failed", presentHr, true);
    if (g->consecutivePaintFailures <= 3) {
      InvalidateRect(g->hwnd, nullptr, FALSE);
    }
    return;
  }
  g->consecutivePaintFailures = 0;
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
    if (c.inSidebarScroll && !ptInRect(g->layout.modelCardViewport, x, y)) continue;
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

int hitOfflineDialogElement(float x, float y) {
  if (!g->offlineDialogOpen) return kOffHitNone;
  if (ptInRect(g->offlineDialogCloseBtn, x, y)) return kOffHitClose;
  if (ptInRect(g->offlineDialogPrimaryBtn, x, y)) {
    if (g->offlinePhase != OfflineDialogPhase::Config || hasOfflineModelsSelected()) {
      return kOffHitPrimary;
    }
  }
  if (g->offlineDialogSecondaryBtn.right > g->offlineDialogSecondaryBtn.left &&
      ptInRect(g->offlineDialogSecondaryBtn, x, y))
    return kOffHitSecondary;
  if (g->offlinePhase == OfflineDialogPhase::Config) {
    for (int i = 0; i < kOffQuickCount; ++i) {
      if (ptInRect(g->offlineQuickRects[i], x, y)) return kOffHitQuickBase + i;
    }
    if (ptInRect(g->offlineModelViewport, x, y)) {
      for (size_t i = 0; i < g->offlineModelRowRects.size(); ++i) {
        if (ptInRect(g->offlineModelRowRects[i], x, y)) {
          return kOffHitModelBase + static_cast<int>(i);
        }
      }
    }
    for (int k = 0; k < 2; ++k) {
      if (ptInRect(g->offlineFormatSegRects[k], x, y)) return kOffHitFormatBase + k;
    }
  }
  return kOffHitNone;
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
    if (ptInRect(g->settingsXlsxSumsRect, x, y)) return kSetHitXlsxVerifySums;
  } else if (g->settingsTab == kSettingsTabEnhance) {
    if (ptInRect(g->settingsEnhanceViewport, x, y)) {
      for (int i = 0; i < kEnhanceItemCount; ++i) {
        if (ptInRect(g->settingsEnhanceRects[i], x, y)) return kSetHitEnhanceBase + i;
      }
      if (ptInRect(g->settingsWatermarkFilterRect, x, y)) return kSetHitWatermarkTextFilter;
    }
  } else if (g->settingsTab == kSettingsTabPdf) {
    if (ptInRect(g->settingsPdfViewport, x, y)) {
      if (ptInRect(g->settingsPdfTextLayerRect, x, y)) return kSetHitPdfTextLayer;
      if (ptInRect(g->settingsPdfMergeRect, x, y)) return kSetHitPdfMergePages;
      if (ptInRect(g->settingsPdfStripNoiseRect, x, y)) return kSetHitPdfStripNoise;
      for (int k = 0; k < 5; ++k) {
        if (ptInRect(g->settingsPdfDpiSegRects[k], x, y)) return kSetHitPdfDpiBase + k;
        if (ptInRect(g->settingsPdfMaxEdgeSegRects[k], x, y)) return kSetHitPdfMaxEdgeBase + k;
      }
      for (int k = 0; k < 3; ++k) {
        if (ptInRect(g->settingsPdfTilingSegRects[k], x, y)) return kSetHitPdfTilingBase + k;
      }
      if (ptInRect(g->settingsPdfRoiSupersampleRect, x, y)) return kSetHitPdfRoiSupersample;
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
    if (ptInRect(g->settingsGeneralViewport, x, y)) {
      for (int k = 0; k < 3; ++k) {
        if (ptInRect(g->settingsCloseSegRects[k], x, y)) return kSetHitCloseActionBase + k;
        if (ptInRect(g->settingsThemeSegRects[k], x, y)) return kSetHitThemeModeBase + k;
        if (ptInRect(g->settingsCacheSegRects[k], x, y)) return kSetHitCachePolicyBase + k;
      }
      for (int k = 0; k < 2; ++k) {
        if (ptInRect(g->settingsPreviewWheelSegRects[k], x, y)) return kSetHitPreviewWheelBase + k;
      }
      if (ptInRect(g->settingsAutoUpdateRect, x, y)) return kSetHitAutoCheckUpdate;
      if (ptInRect(g->settingsNotifyBgRect, x, y)) return kSetHitNotifyWhenBackground;
      if (ptInRect(g->settingsOfflineCardRect, x, y)) return kSetHitOfflineExport;
    }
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

bool hitTableCellClamped(float x, float y, int& outRow, int& outCol) {
  if (g->busy || g->grid.empty() || g->colWidths.empty()) return false;
  const D2D1_RECT_F& body = g->layout.tableBody;
  TableMetrics tm = computeTableMetrics(body);
  const int rows = (int)g->grid.size();
  const int cols = (int)g->colWidths.size();
  if (rows <= 0 || cols <= 0 || tm.colX.size() < 2 || tm.rowY.size() < 2) return false;

  float relX = (x - (body.left + kGridGutterW)) + g->scrollX;
  float relY = (y - (body.top + kGridColHeaderH)) + g->scrollY;

  int col = cols - 1;
  if (relX < tm.colX[0]) {
    col = 0;
  } else {
    for (int c = 0; c < cols; ++c) {
      if (relX < tm.colX[(size_t)(c + 1)]) {
        col = c;
        break;
      }
    }
  }
  int row = rows - 1;
  if (relY < tm.rowY[0]) {
    row = 0;
  } else {
    for (int r = 0; r < rows; ++r) {
      if (relY < tm.rowY[(size_t)(r + 1)]) {
        row = r;
        break;
      }
    }
  }
  outRow = row;
  outCol = col;
  return true;
}

bool hitTableColResizeBorder(float x, float y, int& outCol) {
  if (g->busy || g->grid.empty() || g->colWidths.empty()) return false;
  const D2D1_RECT_F& body = g->layout.tableBody;
  if (y < body.top || y > body.top + kGridColHeaderH ||
      x < body.left + kGridGutterW || x > body.right - kGridSbSize) {
    return false;
  }
  TableMetrics tm = computeTableMetrics(body);
  const float originX = body.left + kGridGutterW - g->scrollX;
  for (int c = 0; c < (int)g->colWidths.size(); ++c) {
    float edgeX = originX + tm.colX[(size_t)(c + 1)];
    if (std::fabs(x - edgeX) <= 5.0f) {
      outCol = c;
      return true;
    }
  }
  return false;
}

bool hitTableRowResizeBorder(float x, float y, int& outRow) {
  if (g->busy || g->grid.empty() || g->colWidths.empty()) return false;
  const D2D1_RECT_F& body = g->layout.tableBody;
  if (x < body.left || x > body.left + kGridGutterW ||
      y < body.top + kGridColHeaderH || y > body.bottom - kGridSbSize) {
    return false;
  }
  TableMetrics tm = computeTableMetrics(body);
  const float originY = body.top + kGridColHeaderH - g->scrollY;
  for (int r = 0; r < (int)g->grid.size(); ++r) {
    float edgeY = originY + tm.rowY[(size_t)(r + 1)];
    if (std::fabs(y - edgeY) <= 4.0f) {
      outRow = r;
      return true;
    }
  }
  return false;
}

bool hitTableColHeader(float x, float y, int& outCol) {
  if (g->busy || g->grid.empty() || g->colWidths.empty()) return false;
  const D2D1_RECT_F& body = g->layout.tableBody;
  if (y < body.top || y >= body.top + kGridColHeaderH ||
      x < body.left + kGridGutterW || x >= body.right - kGridSbSize) {
    return false;
  }
  TableMetrics tm = computeTableMetrics(body);
  float relX = (x - (body.left + kGridGutterW)) + g->scrollX;
  for (int c = 0; c < (int)g->colWidths.size(); ++c) {
    if (relX >= tm.colX[(size_t)c] && relX < tm.colX[(size_t)(c + 1)]) {
      outCol = c;
      return true;
    }
  }
  return false;
}

bool hitTableRowHeader(float x, float y, int& outRow) {
  if (g->busy || g->grid.empty() || g->colWidths.empty()) return false;
  const D2D1_RECT_F& body = g->layout.tableBody;
  if (x < body.left || x >= body.left + kGridGutterW ||
      y < body.top + kGridColHeaderH || y >= body.bottom - kGridSbSize) {
    return false;
  }
  TableMetrics tm = computeTableMetrics(body);
  float relY = (y - (body.top + kGridColHeaderH)) + g->scrollY;
  for (int r = 0; r < (int)g->grid.size(); ++r) {
    if (relY >= tm.rowY[(size_t)r] && relY < tm.rowY[(size_t)(r + 1)]) {
      outRow = r;
      return true;
    }
  }
  return false;
}

bool hitTableCorner(float x, float y) {
  if (g->busy || g->grid.empty() || g->colWidths.empty()) return false;
  const D2D1_RECT_F& body = g->layout.tableBody;
  return x >= body.left && x < body.left + kGridGutterW &&
         y >= body.top && y < body.top + kGridColHeaderH;
}

bool hitTableFillHandle(float x, float y) {
  if (g->busy || g->cellEditing || g->grid.empty()) return false;
  const D2D1_RECT_F& fh = g->fillHandleRect;
  if (fh.right <= fh.left || fh.bottom <= fh.top) return false;
  return x >= fh.left - 3.0f && x <= fh.right + 3.0f &&
         y >= fh.top - 3.0f && y <= fh.bottom + 3.0f;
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

// All shortcuts and preferences are stored in portable settings.json beside the exe
// (or an explicit JSON file passed via --config).
// Missing values fall back to kShortcutMeta defaults; empty (vk == 0) means disabled.
// Returns false only when an explicit configPath could not be read or parsed.
bool loadHotkeySettings(const std::wstring& configPath = L"") {
  g->autoCopyTsv = false;
  g->autoCopyTsvBackground = false;
  g->autoRecognize = false;
  g->enhance = tr::EnhanceOptions{};
  g->pdfOpts = tr::PdfOptions{};
  g->xlsxSmartTypes = false;
  g->xlsxVisualStyle = false;
  g->xlsxVerifySums = false;
  g->xlsxWriteSumFormulas = true;
  g->strictOfflineMode = false;
  g->autoSaveDrafts = true;
  g->allowSensitiveDrafts = false;
  g->settingsReadOnlyNewerSchema = false;
  g->closeAction = kCloseAsk;
  g->themeMode = kThemeFollowSystem;
  g->modelCachePolicy = kModelCacheIdle5Min;
  g->autoCheckUpdate = true;
  g->notifyWhenBackground = true;
  for (int i = 0; i < kShortcutCount; ++i) {
    g->shortcuts[i] = {kShortcutMeta[i].defaultMods, kShortcutMeta[i].defaultVk};
  }
  nlohmann::json j;
  bool loadedOk = true;
  if (!configPath.empty()) {
    j = readJsonObjectFile(configPath, &loadedOk);
    if (!loadedOk) {
      const bool isRelative = configPath.find(L':') == std::wstring::npos &&
                              configPath[0] != L'\\' && configPath[0] != L'/';
      if (isRelative) {
        j = readJsonObjectFile(tr::exeDir() + L"\\" + configPath, &loadedOk);
      }
    }
    if (!loadedOk) return false;
  } else {
    std::lock_guard<std::mutex> lock(settingsFileMutex());
    j = readSettingsJsonLocked();
  }
  if (const auto itSc = j.find("shortcuts"); itSc != j.end() && itSc->is_object()) {
    for (int i = 0; i < kShortcutCount; ++i) {
      const auto it = itSc->find(kShortcutMeta[i].settingKey);
      if (it == itSc->end() || !it->is_object()) continue;
      const UINT mods = it->contains("mods") && (*it)["mods"].is_number_unsigned()
                            ? (*it)["mods"].get<UINT>()
                            : 0u;
      const UINT vk = it->contains("vk") && (*it)["vk"].is_number_unsigned()
                          ? (*it)["vk"].get<UINT>()
                          : 0u;
      if (vk == 0) {
        g->shortcuts[i] = {0, 0};  // explicitly cleared (disabled)
      } else if (isValidShortcutVk(vk)) {
        g->shortcuts[i] = {mods, vk};
      }
    }
  }
  if (j.contains("version") && j["version"].is_number_integer() &&
      j["version"].get<int>() > 2) {
    g->settingsReadOnlyNewerSchema = true;
  }
  const nlohmann::json* cfgObj = nullptr;
  if (const auto itCfg = j.find("settings"); itCfg != j.end() && itCfg->is_object()) {
    cfgObj = &(*itCfg);
  } else if (!configPath.empty() && j.is_object()) {
    // Allow flat JSON objects in --config files (without a wrapping "settings" key).
    cfgObj = &j;
  }
  if (!cfgObj) return loadedOk;
  auto readBool = [&](const char* name, bool& out) -> bool {
    const auto it = cfgObj->find(name);
    if (it == cfgObj->end()) return false;
    if (it->is_boolean()) {
      out = it->get<bool>();
      return true;
    }
    if (it->is_number_integer()) {
      out = (it->get<int64_t>() != 0);
      return true;
    }
    return false;
  };
  auto readInt = [&](const char* name, int& out) -> bool {
    const auto it = cfgObj->find(name);
    if (it == cfgObj->end() || !it->is_number_integer()) return false;
    out = it->get<int>();
    return true;
  };
  auto readFloat = [&](const char* name, float& out) -> bool {
    const auto it = cfgObj->find(name);
    if (it == cfgObj->end() || !it->is_number()) return false;
    out = it->get<float>();
    return true;
  };
  auto readString = [&](const char* name, std::string& out) -> bool {
    const auto it = cfgObj->find(name);
    if (it == cfgObj->end() || !it->is_string()) return false;
    out = it->get<std::string>();
    return true;
  };
  readBool("autoCopyTsv", g->autoCopyTsv);
  g->autoCopyTsvBackground = g->autoCopyTsv;
  readBool("autoCopyTsvBackground", g->autoCopyTsvBackground);
  g->backgroundAction = g->autoCopyTsvBackground ? kBgActionCopyTsv : kBgActionPopup;
  {
    int bgAct = g->backgroundAction;
    if (readInt("backgroundAction", bgAct) && bgAct >= kBgActionPopup &&
        bgAct <= kBgActionSendToWps) {
      g->backgroundAction = bgAct;
      g->autoCopyTsvBackground = (bgAct == kBgActionCopyTsv);
    }
  }
  readBool("autoRecognize", g->autoRecognize);
  bool legacyDenoiseSharpen = false;
  readBool("enhanceDenoiseSharpen", legacyDenoiseSharpen);
  if (legacyDenoiseSharpen) {
    g->enhance.normalizeScan = true;
    g->enhance.denoiseSpeckle = true;
    g->enhance.boostFadedInk = true;
    g->enhance.sharpenBlurry = true;
  }
  for (int i = 0; i < kEnhanceItemCount; ++i) {
    readBool(kEnhanceItems[i].settingKey, g->enhance.*(kEnhanceItems[i].field));
  }
  int v = 0;
  if (readInt("preprocessMode", v)) {
    if (v == static_cast<int>(tr::PreprocessMode::Manual)) {
      g->enhance.mode = tr::PreprocessMode::Manual;
    } else if (v == static_cast<int>(tr::PreprocessMode::Auto) ||
               v < static_cast<int>(tr::PreprocessMode::Manual) ||
               v > static_cast<int>(tr::PreprocessMode::LowQuality)) {
      const bool keepOrient = g->enhance.autoOrient;
      g->enhance = tr::EnhanceOptions{};
      g->enhance.autoOrient = keepOrient;
      g->enhance.mode = tr::PreprocessMode::Auto;
    } else {
      g->enhance = tr::EnhanceOptions::forPreset(static_cast<tr::PreprocessMode>(v),
                                                 g->enhance.autoOrient);
      g->enhance.mode = tr::PreprocessMode::Manual;
    }
  }
  readBool("xlsxSmartTypes", g->xlsxSmartTypes);
  readBool("xlsxVisualStyle", g->xlsxVisualStyle);
  readBool("xlsxVerifySums", g->xlsxVerifySums);
  readBool("xlsxWriteSumFormulas", g->xlsxWriteSumFormulas);
  readBool("strictOfflineMode", g->strictOfflineMode);
  readBool("autoSaveDrafts", g->autoSaveDrafts);
  readBool("allowSensitiveDrafts", g->allowSensitiveDrafts);
  if (readInt("closeAction", v) && v >= 0 && v <= kCloseExitDirect) g->closeAction = v;
  if (readInt("themeMode", v) && v >= 0 && v <= kThemeDark) {
    g->themeMode = v;
    g->manualThemeOverride = (g->themeMode != kThemeFollowSystem);
  }
  if (readInt("previewWheelMode", v) && v >= kPreviewWheelDocument && v <= kPreviewWheelCanvas) {
    g->previewWheelMode = v;
  }
  if (readInt("modelCachePolicy", v) && v >= 0 && v <= kModelCacheKeepResident) {
    g->modelCachePolicy = v;
  }
  readBool("autoCheckUpdate", g->autoCheckUpdate);
  readBool("notifyWhenBackground", g->notifyWhenBackground);
  if (readInt("tableAlgorithm", v) && v >= 0 && v <= 4) {
    g->tableAlgorithm = static_cast<tr::TableAlgorithm>(v);
  }
  if (readInt("vlmDevice", v) && v >= 0 && v <= 2) {
    g->vlmDevice = static_cast<tr::VlmDevice>(v);
  }
  if (readInt("ocrDevice", v) && v >= 0 && v <= 2) {
    g->ocrDevice = static_cast<tr::OcrDevice>(v);
  }
  readBool("pdfTextLayer", g->pdfOpts.textLayer);
  readBool("pdfMergePages", g->pdfOpts.mergePages);
  readBool("pdfStripPageNoise", g->pdfOpts.stripPageNoise);
  if (readInt("pdfDpi", v) && v >= tr::kPdfDpiMin && v <= tr::kPdfDpiMax) g->pdfOpts.dpi = v;
  if (readInt("pdfMaxEdge", v) &&
      (v == 0 || (v >= tr::kPdfMaxEdgeMin && v <= tr::kPdfMaxEdgeMax))) {
    g->pdfOpts.maxLongEdgePx = v;
  }
  if (readInt("detTiling", v) && v >= 0 && v <= 2) {
    g->pdfOpts.detTiling = static_cast<tr::DetTilingMode>(v);
  }
  readBool("pdfRoiSupersample", g->pdfOpts.roiSupersample);
  readBool("sidebarCollapsed", g->sidebarCollapsed);
  readBool("advancedExpanded", g->advancedExpanded);
  readBool("alwaysOnTop", g->alwaysOnTop);
  float fv = 0.0f;
  if (readFloat("splitRatio", fv) && std::isfinite(fv)) {
    g->splitRatio = std::clamp(fv, 0.25f, 0.72f);
  }
  if (readFloat("editBrushRadiusNorm", fv) && std::isfinite(fv)) {
    g->editBrushRadiusNorm = std::clamp(fv, 0.006f, 0.080f);
  }
  if (readFloat("compareSplitX", fv) && std::isfinite(fv)) {
    g->compareSplitX = std::clamp(fv, 0.05f, 0.95f);
  }
  if (readInt("settingsTab", v) && v >= 0 && v < kSettingsTabCount) g->settingsTab = v;
  if (readInt("popupSelected", v) && v >= 0 && v < kExportOptionCount) g->popupSelected = v;
  readString("watermarkTextFilter", g->watermarkTextFilter);
  readString("ocrSource", g->ocrSource);
  readString("structureModel", g->structureModel);
  readString("detModel", g->detModel);
  readString("recModel", g->recModel);
  int wx = 0, wy = 0, ww = 0, wh = 0;
  if (readInt("windowX", wx) && readInt("windowY", wy) && readInt("windowW", ww) &&
      readInt("windowH", wh) && ww >= 320 && wh >= 240) {
    g->windowPlacementValid = true;
    g->windowX = wx;
    g->windowY = wy;
    g->windowW = ww;
    g->windowH = wh;
  }
  readBool("windowMaximized", g->windowMaximized);
  return loadedOk;
}

bool captureWindowPlacement() {
  if (!g || !g->hwnd) return false;
  const bool maximized = IsZoomed(g->hwnd) != FALSE;
  const bool minimized = IsIconic(g->hwnd) != FALSE;
  int nx = g->windowX;
  int ny = g->windowY;
  int nw = g->windowW;
  int nh = g->windowH;
  bool valid = g->windowPlacementValid;
  if (!maximized && !minimized) {
    RECT rc{};
    if (GetWindowRect(g->hwnd, &rc) && (rc.right - rc.left) >= 320 && (rc.bottom - rc.top) >= 240) {
      nx = rc.left;
      ny = rc.top;
      nw = rc.right - rc.left;
      nh = rc.bottom - rc.top;
      valid = true;
    }
  } else if (!valid) {
    WINDOWPLACEMENT wp{sizeof(wp)};
    if (GetWindowPlacement(g->hwnd, &wp)) {
      const int w = wp.rcNormalPosition.right - wp.rcNormalPosition.left;
      const int h = wp.rcNormalPosition.bottom - wp.rcNormalPosition.top;
      if (w >= 320 && h >= 240) {
        HMONITOR mon = MonitorFromWindow(g->hwnd, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{sizeof(mi)};
        int offX = 0, offY = 0;
        if (GetMonitorInfoW(mon, &mi)) {
          offX = mi.rcWork.left - mi.rcMonitor.left;
          offY = mi.rcWork.top - mi.rcMonitor.top;
        }
        nx = wp.rcNormalPosition.left + offX;
        ny = wp.rcNormalPosition.top + offY;
        nw = w;
        nh = h;
        valid = true;
      }
    }
  }
  const bool changed = valid != g->windowPlacementValid || nx != g->windowX || ny != g->windowY ||
                       nw != g->windowW || nh != g->windowH || maximized != g->windowMaximized;
  g->windowPlacementValid = valid;
  g->windowX = nx;
  g->windowY = ny;
  g->windowW = nw;
  g->windowH = nh;
  g->windowMaximized = maximized;
  return changed;
}

void saveHotkeySettings() {
  if (!g || !g->persistSettings || g->settingsReadOnlyNewerSchema) return;
  std::lock_guard<std::mutex> lock(settingsFileMutex());
  nlohmann::json j = readSettingsJsonLocked();
  j["version"] = 2;
  nlohmann::json sc = nlohmann::json::object();
  for (int i = 0; i < kShortcutCount; ++i) {
    sc[kShortcutMeta[i].settingKey] = {{"mods", g->shortcuts[i].mods}, {"vk", g->shortcuts[i].vk}};
  }
  j["shortcuts"] = std::move(sc);
  j["settings"] = {
      {"autoCopyTsv", g->autoCopyTsv},
      {"autoCopyTsvBackground", g->backgroundAction == kBgActionCopyTsv},
      {"backgroundAction", g->backgroundAction},
      {"autoRecognize", g->autoRecognize},
      {"enhanceCropMargins", g->enhance.cropMargins},
      {"enhanceStripWindowChrome", g->enhance.stripWindowChrome},
      {"enhanceCropTableRoi", g->enhance.cropTableRoi},
      {"enhanceDewarpPerspective", g->enhance.dewarpPerspective},
      {"enhanceDeskew", g->enhance.deskew},
      {"enhanceInvertDarkMode", g->enhance.invertDarkMode},
      {"enhanceWatermark", g->enhance.removeWatermark},
      {"enhanceRedStamp", g->enhance.removeRedStamp},
      {"enhanceNormalizeScan", g->enhance.normalizeScan},
      {"enhanceDenoiseSpeckle", g->enhance.denoiseSpeckle},
      {"enhanceBoostFadedInk", g->enhance.boostFadedInk},
      {"enhanceSharpenBlurry", g->enhance.sharpenBlurry},
      {"enhanceRefineLowConf", g->enhance.refineLowConf},
      {"enhanceColorRules", g->enhance.colorRules},
      {"watermarkTextFilter", g->watermarkTextFilter},
      {"preprocessMode", static_cast<int>(g->enhance.mode)},
      {"xlsxSmartTypes", g->xlsxSmartTypes},
      {"xlsxVisualStyle", g->xlsxVisualStyle},
      {"xlsxVerifySums", g->xlsxVerifySums},
      {"xlsxWriteSumFormulas", g->xlsxWriteSumFormulas},
      {"strictOfflineMode", g->strictOfflineMode},
      {"autoSaveDrafts", g->autoSaveDrafts},
      {"allowSensitiveDrafts", g->allowSensitiveDrafts},
      {"autoCheckUpdate", g->autoCheckUpdate},
      {"closeAction", g->closeAction},
      {"themeMode", g->themeMode},
      {"previewWheelMode", g->previewWheelMode},
      {"modelCachePolicy", g->modelCachePolicy},
      {"notifyWhenBackground", g->notifyWhenBackground},
      {"tableAlgorithm", static_cast<int>(g->tableAlgorithm)},
      {"vlmDevice", static_cast<int>(g->vlmDevice)},
      {"ocrDevice", static_cast<int>(g->ocrDevice)},
      {"pdfTextLayer", g->pdfOpts.textLayer},
      {"pdfMergePages", g->pdfOpts.mergePages},
      {"pdfStripPageNoise", g->pdfOpts.stripPageNoise},
      {"pdfDpi", std::clamp(g->pdfOpts.dpi, tr::kPdfDpiMin, tr::kPdfDpiMax)},
      {"pdfMaxEdge",
       g->pdfOpts.maxLongEdgePx <= 0
           ? 0
           : std::clamp(g->pdfOpts.maxLongEdgePx, tr::kPdfMaxEdgeMin, tr::kPdfMaxEdgeMax)},
      {"detTiling", static_cast<int>(g->pdfOpts.detTiling)},
      {"pdfRoiSupersample", g->pdfOpts.roiSupersample},
      {"sidebarCollapsed", g->sidebarCollapsed},
      {"advancedExpanded", g->advancedExpanded},
      {"alwaysOnTop", g->alwaysOnTop},
      {"splitRatio", std::clamp(g->splitRatio, 0.25f, 0.72f)},
      {"editBrushRadiusNorm", std::clamp(g->editBrushRadiusNorm, 0.006f, 0.080f)},
      {"compareSplitX", std::clamp(g->compareSplitX, 0.05f, 0.95f)},
      {"settingsTab", std::clamp(g->settingsTab, 0, kSettingsTabCount - 1)},
      {"popupSelected", std::clamp(g->popupSelected, 0, kExportOptionCount - 1)},
      {"ocrSource", g->ocrSource},
      {"structureModel", g->structureModel},
      {"detModel", g->detModel},
      {"recModel", g->recModel},
      {"windowMaximized", g->windowMaximized},
  };
  if (g->windowPlacementValid) {
    j["settings"]["windowX"] = g->windowX;
    j["settings"]["windowY"] = g->windowY;
    j["settings"]["windowW"] = g->windowW;
    j["settings"]["windowH"] = g->windowH;
  }
  writeSettingsJsonLocked(j);
}

void applyModelCachePolicyAfterRun() {
  if (!g->hwnd) return;
  KillTimer(g->hwnd, kModelIdleTimerId);
  if (g->busy) return;
  if (g->modelCachePolicy == kModelCacheReleaseNow) {
    {
      std::lock_guard<std::mutex> lock(g->recMutex);
      if (g->cachedRec) g->cachedRec->releaseModels();
    }
    trimProcessMemory();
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

void setBackgroundAction(int action) {
  g->backgroundAction = std::clamp(action, kBgActionPopup, kBgActionSendToWps);
  g->autoCopyTsvBackground = (g->backgroundAction == kBgActionCopyTsv);
  saveHotkeySettings();
  syncControlStates();
  if (g->hwnd) InvalidateRect(g->hwnd, nullptr, FALSE);
}

void toggleAutoCopyTsvBackground() {
  setBackgroundAction((g->backgroundAction + 1) % 3);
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
  g->offlineDialogOpen = false;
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
    g->xlsxVerifySums = false;
    saveHotkeySettings();
    syncControlStates();
  } else if (g->settingsTab == kSettingsTabEnhance) {
    g->enhance = tr::EnhanceOptions{};
    g->watermarkTextFilter.clear();
    saveHotkeySettings();
    syncControlStates();
  } else if (g->settingsTab == kSettingsTabPdf) {
    g->pdfOpts.textLayer = true;
    g->pdfOpts.mergePages = true;
    g->pdfOpts.stripPageNoise = true;
    g->pdfOpts.dpi = 200;
    g->pdfOpts.maxLongEdgePx = 0;
    g->pdfOpts.detTiling = tr::DetTilingMode::Auto;
    g->pdfOpts.roiSupersample = true;
    saveHotkeySettings();
    syncControlStates();
  } else if (g->settingsTab == kSettingsTabGeneral) {
    g->closeAction = kCloseAsk;
    g->previewWheelMode = kPreviewWheelDocument;
    g->modelCachePolicy = kModelCacheIdle5Min;
    g->autoCheckUpdate = true;
    g->notifyWhenBackground = true;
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
  if (g->d3dDevice && FAILED(g->d3dDevice->GetDeviceRemovedReason())) {
    discardDeviceResources("device_removed_on_show", g->d3dDevice->GetDeviceRemovedReason(), true);
  }
  g->consecutivePaintFailures = 0;
  ShowWindow(g->hwnd, IsIconic(g->hwnd) ? SW_RESTORE : SW_SHOW);
  SetForegroundWindow(g->hwnd);
  InvalidateRect(g->hwnd, nullptr, FALSE);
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

bool isAppInForeground() {
  if (!g || !g->hwnd) return false;
  HWND fg = GetForegroundWindow();
  if (!fg) return false;
  if (fg == g->hwnd && IsWindowVisible(g->hwnd) && !IsIconic(g->hwnd)) return true;
  if (g->popupHwnd && fg == g->popupHwnd && IsWindowVisible(g->popupHwnd)) return true;
  return false;
}

void updateTrayTooltip() {
  if (!g->trayAdded) return;
  NOTIFYICONDATAW& nid = g->trayIcon;
  nid.uFlags = NIF_TIP | NIF_SHOWTIP;
  std::wstring tip;
  if (g->busy) {
    const wchar_t* verb =
        (g->progressPhase == ProgressPhase::ModelDownload) ? L"正在准备模型" : L"正在识别";
    if (!g->indeterminate && g->progressPct >= 0) {
      tip = std::wstring(L"表格识别工具 — ") + verb + L" " + std::to_wstring(g->progressPct) + L"%";
    } else if (!g->progressStage.empty()) {
      tip = L"表格识别工具 — " + g->progressStage;
    } else {
      tip = std::wstring(L"表格识别工具 — ") + verb + L"…";
    }
  } else if (isGlobalHotkeyActive()) {
    tip = L"表格识别工具 — " +
          hotkeyToString(g->shortcuts[kScGlobalClipboard].mods,
                         g->shortcuts[kScGlobalClipboard].vk) +
          L" 识别剪贴板图片";
  } else {
    tip = L"表格识别工具";
  }
  lstrcpynW(nid.szTip, tip.c_str(), ARRAYSIZE(nid.szTip));
  Shell_NotifyIconW(NIM_MODIFY, &nid);
}

void updateTaskbarAndTitleProgress() {
  if (!g || !g->hwnd) return;
  const int curPct = g->busy ? (g->indeterminate ? -1 : std::clamp(g->progressPct, 0, 100)) : -2;
  const ProgressPhase curPhase = g->busy ? g->progressPhase : ProgressPhase::None;
  if (curPct == g->lastTaskbarPct && curPhase == g->lastTaskbarPhase && !g->taskbarErrorState) {
    return;
  }
  g->lastTaskbarPct = curPct;
  g->lastTaskbarPhase = curPhase;

  if (g->taskbarList) {
    if (g->busy) {
      if (g->indeterminate) {
        g->taskbarList->SetProgressState(g->hwnd, TBPF_INDETERMINATE);
      } else {
        g->taskbarList->SetProgressState(g->hwnd, TBPF_NORMAL);
        g->taskbarList->SetProgressValue(g->hwnd, (ULONGLONG)std::clamp(g->progressPct, 0, 100),
                                         100);
      }
    } else if (g->taskbarErrorState) {
      g->taskbarList->SetProgressState(g->hwnd, TBPF_ERROR);
      g->taskbarList->SetProgressValue(g->hwnd, 100, 100);
    } else {
      g->taskbarList->SetProgressState(g->hwnd, TBPF_NOPROGRESS);
    }
  }

  std::wstring title = L"表格识别工具 " APP_VERSION_W;
  if (g->busy) {
    if (!g->indeterminate && g->progressPct >= 0) {
      title = L"[" + std::to_wstring(std::clamp(g->progressPct, 0, 100)) + L"%] " + title;
    } else {
      const wchar_t* tag =
          (g->progressPhase == ProgressPhase::ModelDownload) ? L"[下载中] " : L"[识别中] ";
      title = std::wstring(tag) + title;
    }
  }
  SetWindowTextW(g->hwnd, title.c_str());
  updateTrayTooltip();
}

void clearTaskbarErrorState() {
  if (!g || !g->taskbarErrorState) return;
  g->taskbarErrorState = false;
  if (g->taskbarList && g->hwnd && !g->busy) {
    g->taskbarList->SetProgressState(g->hwnd, TBPF_NOPROGRESS);
  }
}

struct UpdateCheckOutcome {
  bool manual = false;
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
  g->offlineDialogOpen = false;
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
  if (g->strictOfflineMode) {
    if (manual) {
      setInfoBar(InfoSeverity::Info, L"当前处于「严格离线模式」，已禁用联网检查更新。");
    }
    return;
  }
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
  const std::wstring appDir = tr::exeDir();
  const std::string softwareManifest = g_config.softwareManifest;
  const std::string appVersion = APP_VERSION_STRING;
  const HWND targetHwnd = g->hwnd;

  g->updater = std::thread([owner, repo, softwareManifest, appVersion, appDir, manual,
                            targetHwnd]() {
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

void showTrayBalloon(const std::wstring& title, const std::wstring& msg, DWORD infoFlags,
                     BalloonClickAction clickAction) {
  if (!g->trayAdded || !g->notifyWhenBackground) return;
  // Notify whenever the window is not in the foreground (hidden in the tray, minimized to the
  // taskbar, or covered behind another application). When the window or result popup is already
  // active in the foreground, skip the balloon to avoid duplicating the in-window info bar.
  if (isAppInForeground()) return;
  g->lastBalloonAction = clickAction;
  NOTIFYICONDATAW& nid = g->trayIcon;
  nid.uFlags = NIF_INFO;
  nid.dwInfoFlags = infoFlags | NIIF_RESPECT_QUIET_TIME;
  lstrcpynW(nid.szInfoTitle, title.c_str(), ARRAYSIZE(nid.szInfoTitle));
  lstrcpynW(nid.szInfo, msg.c_str(), ARRAYSIZE(nid.szInfo));
  Shell_NotifyIconW(NIM_MODIFY, &nid);
}

constexpr wchar_t kHudClassName[] = L"Snap2ExcelStatusHudClass";
constexpr UINT_PTR kHudHideTimerId = 1;

LRESULT CALLBACK statusHudProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
  switch (msg) {
    case WM_TIMER:
      if (wParam == kHudHideTimerId) {
        KillTimer(hwnd, kHudHideTimerId);
        ShowWindow(hwnd, SW_HIDE);
      }
      return 0;
    case WM_LBUTTONUP:
      KillTimer(hwnd, kHudHideTimerId);
      ShowWindow(hwnd, SW_HIDE);
      return 0;
    case WM_PAINT: {
      PAINTSTRUCT ps{};
      HDC hdc = BeginPaint(hwnd, &ps);
      RECT rc{};
      GetClientRect(hwnd, &rc);
      const bool dark = g ? g->dark : false;
      const COLORREF bg = dark ? RGB(34, 38, 46) : RGB(250, 251, 253);
      const COLORREF border =
          (g && g->hudError) ? RGB(210, 68, 68) : (dark ? RGB(68, 128, 224) : RGB(0, 103, 192));
      const COLORREF titleCol =
          (g && g->hudError) ? RGB(224, 82, 82) : (dark ? RGB(242, 245, 250) : RGB(24, 28, 36));
      const COLORREF subCol = dark ? RGB(180, 188, 200) : RGB(84, 92, 106);

      HBRUSH br = CreateSolidBrush(bg);
      HPEN pen = CreatePen(PS_SOLID, 2, border);
      HGDIOBJ oldBr = SelectObject(hdc, br);
      HGDIOBJ oldPen = SelectObject(hdc, pen);
      RoundRect(hdc, rc.left + 1, rc.top + 1, rc.right - 1, rc.bottom - 1, 12, 12);
      SelectObject(hdc, oldPen);
      SelectObject(hdc, oldBr);
      DeleteObject(pen);
      DeleteObject(br);

      SetBkMode(hdc, TRANSPARENT);
      const int dpi = GetDpiForWindow(hwnd);
      const int titleH = -MulDiv(10, dpi, 72);
      const int subH = -MulDiv(9, dpi, 72);
      HFONT fTitle = CreateFontW(titleH, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                                 DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                 CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Microsoft YaHei UI");
      HFONT fSub = CreateFontW(subH, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                               OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                               DEFAULT_PITCH, L"Microsoft YaHei UI");
      const int padX = MulDiv(14, dpi, 96);
      const int padY = MulDiv(10, dpi, 96);
      RECT rTitle{padX, padY, rc.right - padX, padY + MulDiv(22, dpi, 96)};
      RECT rSub{padX, rTitle.bottom + MulDiv(2, dpi, 96), rc.right - padX, rc.bottom - padY};

      HGDIOBJ oldFont = SelectObject(hdc, fTitle);
      SetTextColor(hdc, titleCol);
      if (g) {
        DrawTextW(hdc, g->hudTitle.c_str(), -1, &rTitle,
                  DT_LEFT | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
        SelectObject(hdc, fSub);
        SetTextColor(hdc, subCol);
        DrawTextW(hdc, g->hudDetail.c_str(), -1, &rSub,
                  DT_LEFT | DT_WORDBREAK | DT_END_ELLIPSIS | DT_NOPREFIX);
      }
      SelectObject(hdc, oldFont);
      DeleteObject(fTitle);
      DeleteObject(fSub);
      EndPaint(hwnd, &ps);
      return 0;
    }
    default:
      return DefWindowProcW(hwnd, msg, wParam, lParam);
  }
}

void hideStatusHud() {
  if (!g || !g->hudHwnd) return;
  KillTimer(g->hudHwnd, kHudHideTimerId);
  ShowWindow(g->hudHwnd, SW_HIDE);
}

void showStatusHud(const std::wstring& title, const std::wstring& detail, bool isError,
                   int autoHideMs) {
  if (!g || !g->notifyWhenBackground) return;
  if (!g->autoExportPath.empty() || g->autoCopyAndExit) return;
  g->hudTitle = title;
  g->hudDetail = detail;
  g->hudError = isError;

  static bool registered = false;
  if (!registered) {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = statusHudProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kHudClassName;
    RegisterClassExW(&wc);
    registered = true;
  }

  RECT work{};
  SystemParametersInfoW(SPI_GETWORKAREA, 0, &work, 0);
  const int dpi = g->hwnd ? (int)GetDpiForWindow(g->hwnd) : 96;
  const int w = MulDiv(340, dpi, 96);
  const int h = MulDiv(72, dpi, 96);
  const int margin = MulDiv(16, dpi, 96);
  const int x = work.right - w - margin;
  const int y = work.bottom - h - margin;

  if (!g->hudHwnd) {
    g->hudHwnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED, kHudClassName, L"",
        WS_POPUP, x, y, w, h, nullptr, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!g->hudHwnd) return;
    SetLayeredWindowAttributes(g->hudHwnd, 0, 240, LWA_ALPHA);
  } else {
    SetWindowPos(g->hudHwnd, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE);
  }

  KillTimer(g->hudHwnd, kHudHideTimerId);
  ShowWindow(g->hudHwnd, SW_SHOWNOACTIVATE);
  InvalidateRect(g->hudHwnd, nullptr, TRUE);
  UpdateWindow(g->hudHwnd);
  if (autoHideMs > 0) {
    SetTimer(g->hudHwnd, kHudHideTimerId, (UINT)autoHideMs, nullptr);
  }
}

void showTrayMenu() {
  applyWin32DarkMenuTheme(g->dark);
  HMENU menu = CreatePopupMenu();
  if (!menu) return;
  AppendMenuW(menu, MF_STRING, kTrayMenuShow, L"显示主窗口");
  AppendMenuW(menu, MF_STRING, kTrayMenuSettings, L"设置…");
  AppendMenuW(menu, MF_STRING, kTrayMenuHotkey, L"识别剪贴板图片");
  HMENU bgMenu = CreatePopupMenu();
  if (bgMenu) {
    AppendMenuW(bgMenu,
                MF_STRING | (g->backgroundAction == kBgActionPopup ? MF_CHECKED : MF_UNCHECKED),
                kTrayMenuBgPopup, L"弹出快捷导出窗口");
    AppendMenuW(bgMenu,
                MF_STRING | (g->backgroundAction == kBgActionCopyTsv ? MF_CHECKED : MF_UNCHECKED),
                kTrayMenuAutoCopyTsv, L"自动复制表格 (TSV)");
    AppendMenuW(
        bgMenu,
        MF_STRING | (g->backgroundAction == kBgActionSendToWps ? MF_CHECKED : MF_UNCHECKED),
        kTrayMenuBgWps, L"自动写入 WPS");
    AppendMenuW(menu, MF_POPUP, (UINT_PTR)bgMenu, L"后台识别默认动作");
  }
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

struct OfflineProgressMsg {
  int pct = -1;
  std::wstring stage;
};

struct OfflineBuildOutcome {
  tr::OfflineBuildResult result;
};

tr::OfflineSelectionContext currentOfflineSelection() {
  tr::OfflineSelectionContext sel;
  sel.tableAlgorithm = static_cast<int>(g->tableAlgorithm);
  sel.structureModel = g->structureModel;
  sel.detModel = g->detModel;
  sel.recModel = g->recModel;
  return sel;
}

bool hasOfflineModelsSelected() {
  for (bool c : g->offlineModelChecked) {
    if (c) return true;
  }
  return false;
}

tr::OfflineCustomSelection buildCustomOfflineSelection() {
  tr::OfflineCustomSelection out;
  const size_t n = std::min(g->offlineModelItems.size(), g->offlineModelChecked.size());
  for (size_t i = 0; i < n; ++i) {
    if (!g->offlineModelChecked[i]) continue;
    const auto& item = g->offlineModelItems[i];
    if (item.isVlm) {
      out.includeVlm = true;
    } else {
      out.onnxModelIds.push_back(item.id);
    }
  }
  return out;
}

std::vector<bool> computeOfflineQuickMask(int quickIdx, const tr::ModelCatalog& cat) {
  std::vector<bool> mask(g->offlineModelItems.size(), false);
  if (quickIdx == 5) return mask;  // 清空
  if (quickIdx == 4) {
    mask.assign(g->offlineModelItems.size(), true);  // 全选
    return mask;
  }
  if (quickIdx == 3) {
    for (size_t i = 0; i < g->offlineModelItems.size(); ++i) {
      mask[i] = g->offlineModelItems[i].ready;  // 仅本地已有
    }
    return mask;
  }
  tr::OfflineModelPreset preset = tr::OfflineModelPreset::RecommendedOcr;
  if (quickIdx == 1) preset = tr::OfflineModelPreset::FullWithVlm;
  if (quickIdx == 2) preset = tr::OfflineModelPreset::CurrentSelection;
  const tr::OfflinePlan p = tr::planOfflineBundle(
      g_config, cat, tr::exeDir(), g->modelsDir, preset, currentOfflineSelection());
  for (size_t i = 0; i < g->offlineModelItems.size(); ++i) {
    const auto& item = g->offlineModelItems[i];
    if (item.isVlm) {
      mask[i] = p.includeVlm;
    } else {
      mask[i] = (std::find(p.onnxModelIds.begin(), p.onnxModelIds.end(), item.id) !=
                 p.onnxModelIds.end());
    }
  }
  return mask;
}

void refreshOfflinePlanFromChecks() {
  tr::ModelCatalog cat;
  tr::loadModelCatalog(cat);
  const tr::OfflineCustomSelection customSel = buildCustomOfflineSelection();
  g->offlineCurrentPlan =
      tr::planOfflineBundleCustom(g_config, cat, tr::exeDir(), g->modelsDir, customSel);

  g->offlineActiveQuick = -1;
  for (int q = 0; q < 5; ++q) {
    if (g->offlineModelChecked == computeOfflineQuickMask(q, cat)) {
      g->offlineActiveQuick = q;
      break;
    }
  }
}

void applyOfflineQuickPreset(int quickIdx) {
  tr::ModelCatalog cat;
  tr::loadModelCatalog(cat);
  g->offlineModelChecked = computeOfflineQuickMask(quickIdx, cat);
  refreshOfflinePlanFromChecks();
}

void refreshOfflinePlans() {
  tr::ModelCatalog cat;
  tr::loadModelCatalog(cat);

  // Preserve previous selection by model id if the list was already initialized.
  std::map<std::string, bool> prevChecked;
  const bool hadPrev =
      !g->offlineModelItems.empty() && g->offlineModelItems.size() == g->offlineModelChecked.size();
  if (hadPrev) {
    for (size_t i = 0; i < g->offlineModelItems.size(); ++i) {
      prevChecked[g->offlineModelItems[i].id] = g->offlineModelChecked[i];
    }
  }

  g->offlineModelItems = tr::listOfflineModelItems(g_config, cat, g->modelsDir);
  if (!hadPrev) {
    g->offlineModelChecked = computeOfflineQuickMask(0, cat);
  } else {
    g->offlineModelChecked.assign(g->offlineModelItems.size(), false);
    for (size_t i = 0; i < g->offlineModelItems.size(); ++i) {
      auto it = prevChecked.find(g->offlineModelItems[i].id);
      if (it != prevChecked.end()) g->offlineModelChecked[i] = it->second;
    }
  }
  refreshOfflinePlanFromChecks();
}

void openOfflineDialog() {
  if (g->settingsOpen) closeSettings();
  g->closeDialogOpen = false;
  g->updateDialogOpen = false;
  g->openCombo = -1;
  if (!g->offlineRunning) {
    g->offlinePhase = OfflineDialogPhase::Config;
    g->offlineErrorMessage.clear();
    g->offlineModelScrollY = 0.0f;
    refreshOfflinePlans();
  }
  g->offlineDialogOpen = true;
  g->offlineDialogHot = kOffHitNone;
  g->offlineDialogDown = kOffHitNone;
  layoutModals();
  InvalidateRect(g->hwnd, nullptr, FALSE);
}

void closeOfflineDialog() {
  if (!g->offlineDialogOpen) return;
  g->offlineDialogOpen = false;
  g->offlineDialogHot = kOffHitNone;
  g->offlineDialogDown = kOffHitNone;
  InvalidateRect(g->hwnd, nullptr, FALSE);
}

bool pickOfflineOutputPath(std::wstring& outPath) {
  const wchar_t* presetTag = L"custom";
  if (g->offlineActiveQuick == 0) {
    presetTag = L"ocr";
  } else if (g->offlineActiveQuick == 1) {
    presetTag = L"full";
  } else if (g->offlineActiveQuick == 4) {
    presetTag = L"all";
  }
  const std::wstring baseName =
      std::wstring(L"Snap2Excel-PP-v" APP_VERSION_W L"-offline-") + presetTag;

  if (g->offlineFormat == tr::OfflineOutputFormat::Zip) {
    IFileSaveDialog* dlg = nullptr;
    if (FAILED(CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&dlg)))) {
      setInfoBar(InfoSeverity::Error, L"无法打开保存对话框。");
      return false;
    }
    COMDLG_FILTERSPEC filters[] = {
        {L"ZIP 压缩包 (*.zip)", L"*.zip"},
    };
    dlg->SetTitle(L"选择离线版压缩包保存位置");
    dlg->SetFileTypes(ARRAYSIZE(filters), filters);
    dlg->SetDefaultExtension(L"zip");
    dlg->SetFileName((baseName + L".zip").c_str());
    bool picked = false;
    if (SUCCEEDED(dlg->Show(g->hwnd))) {
      IShellItem* item = nullptr;
      if (SUCCEEDED(dlg->GetResult(&item))) {
        PWSTR path = nullptr;
        if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
          outPath = path;
          CoTaskMemFree(path);
          picked = true;
        }
        release(item);
      }
    }
    release(dlg);
    return picked;
  }

  IFileOpenDialog* dlg = nullptr;
  if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER,
                              IID_PPV_ARGS(&dlg)))) {
    setInfoBar(InfoSeverity::Error, L"无法打开文件夹选择对话框。");
    return false;
  }
  DWORD opts = 0;
  if (SUCCEEDED(dlg->GetOptions(&opts))) {
    dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
  }
  dlg->SetTitle(L"选择离线版输出目录（将在其下创建便携版文件夹）");
  bool picked = false;
  if (SUCCEEDED(dlg->Show(g->hwnd))) {
    IShellItem* item = nullptr;
    if (SUCCEEDED(dlg->GetResult(&item))) {
      PWSTR path = nullptr;
      if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
        std::wstring parent = path;
        CoTaskMemFree(path);
        while (parent.size() > 3 && (parent.back() == L'\\' || parent.back() == L'/')) {
          parent.pop_back();
        }
        outPath = parent + L"\\" + baseName;
        picked = true;
      }
      release(item);
    }
  }
  release(dlg);
  return picked;
}

void startOfflineBuild() {
  if (g->offlineRunning) return;
  if (!hasOfflineModelsSelected()) {
    setInfoBar(InfoSeverity::Warning, L"请至少勾选一个要内置的模型。");
    return;
  }
  if (g->offlineWorker.joinable()) g->offlineWorker.join();

  std::wstring outPath;
  if (!pickOfflineOutputPath(outPath) || outPath.empty()) return;

  tr::OfflineBuildRequest req;
  req.exeDirectory = tr::exeDir();
  req.modelsDirectory = g->modelsDir;
  req.outputPath = outPath;
  req.preset = tr::OfflineModelPreset::Custom;
  req.format = g->offlineFormat;
  req.selection = currentOfflineSelection();
  req.customSelection = buildCustomOfflineSelection();
  req.appVersion = APP_VERSION_STRING;

  g->offlineRunning = true;
  g->offlineCancel = false;
  g->offlinePhase = OfflineDialogPhase::Running;
  g->offlineProgressPct = 0;
  g->animOfflineProgressPct = 0.0f;
  g->offlineProgressStage = L"正在检查本地模型与程序文件…";
  g->offlineOutputPath = outPath;
  g->offlineOutputBytes = 0;
  g->offlineFileCount = 0;
  g->offlineErrorMessage.clear();
  layoutModals();
  ensureAnimTimer();
  InvalidateRect(g->hwnd, nullptr, FALSE);

  const HWND hwnd = g->hwnd;
  const tr::AppConfig cfgCopy = g_config;
  g->offlineWorker = std::thread([hwnd, cfgCopy, req]() {
    tr::ModelCatalog cat;
    tr::loadModelCatalog(cat);
    auto prog = [hwnd](int pct, const std::wstring& stage) {
      auto* msg = new OfflineProgressMsg{pct, stage};
      if (!PostMessageW(hwnd, WM_APP_OFFLINE_PROGRESS, 0, reinterpret_cast<LPARAM>(msg))) {
        delete msg;
      }
    };
    auto* outcome = new OfflineBuildOutcome{};
    outcome->result = tr::buildOfflineBundle(cfgCopy, cat, req, prog, &g->offlineCancel);
    if (!PostMessageW(hwnd, WM_APP_OFFLINE_DONE, 0, reinterpret_cast<LPARAM>(outcome))) {
      delete outcome;
    }
  });
}

void cancelOfflineBuild() {
  if (!g->offlineRunning) return;
  g->offlineCancel = true;
  InvalidateRect(g->hwnd, nullptr, FALSE);
}

void revealOfflineOutput() {
  if (g->offlineOutputPath.empty()) return;
  const std::wstring arg = L"/select,\"" + g->offlineOutputPath + L"\"";
  ShellExecuteW(g->hwnd, L"open", L"explorer.exe", arg.c_str(), nullptr, SW_SHOWNORMAL);
}

void requestExit() {
  if (!confirmDiscardOrSaveUnsaved(L"退出程序")) return;
  g->closeDialogOpen = false;
  g->updateDialogOpen = false;
  g->offlineDialogOpen = false;
  DestroyWindow(g->hwnd);
}

void minimizeToTray() {
  g->closeDialogOpen = false;
  g->updateDialogOpen = false;
  g->offlineDialogOpen = false;
  ShowWindow(g->hwnd, SW_HIDE);
  if (!g->busy) {
    if (!g->editBarOpen && !g->imageCleanup.isActive()) {
      g->previewCleanupCache.clear();
      g->previewRawBgr.release();
      cancelPendingCleanupJobs(/*clearWorkerCache=*/true);
    }
    if (g->modelCachePolicy == kModelCacheReleaseNow) {
      std::lock_guard<std::mutex> lock(g->recMutex);
      if (g->cachedRec) g->cachedRec->releaseModels();
    }
    trimProcessMemory();
  }
  // Remind once per session that a staged update waits for exit (the tray menu keeps
  // showing it on every open, so repeating the balloon on each minimize would nag).
  if (!g->stagedUpdateVersion.empty() && !g->stagedUpdateReminded) {
    g->stagedUpdateReminded = true;
    showTrayBalloon(L"新版本 " + formatVersionLabel(g->stagedUpdateVersion) + L" 已就绪",
                    L"退出程序后会自动更新；也可点击此通知或在托盘右键菜单中查看。",
                    NIIF_INFO, BalloonClickAction::OpenUpdate);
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
    HRESULT hr = g->dxgiFactory->CreateSwapChainForComposition(g->dxgiDevice, &scDesc, nullptr,
                                                               &s.swapChain);
    if (FAILED(hr)) {
      if (isDeviceLostHr(hr) || !g->usingWarpRender) {
        discardDeviceResources("popup_create_swapchain_failed", hr, true);
      }
      return;
    }
    s.dcompVisual->SetContent(s.swapChain);
    HRESULT commitHr = g->dcompDevice->Commit();
    if (FAILED(commitHr) && isDeviceLostHr(commitHr)) {
      discardDeviceResources("popup_dcomp_commit_failed", commitHr, true);
      return;
    }
  } else if (pxW != s.w || pxH != s.h) {
    HRESULT hr = s.swapChain->ResizeBuffers(0, pxW, pxH, DXGI_FORMAT_B8G8R8A8_UNORM, 0);
    if (FAILED(hr)) {
      if (isDeviceLostHr(hr)) {
        discardDeviceResources("popup_resize_buffers_device_lost", hr, true);
      } else {
        release(s.swapChain);
        s.w = s.h = 0;
        s.surfaceDpi = 0.0f;
      }
      return;
    }
  }

  IDXGISurface* dxgiSurface = nullptr;
  HRESULT bufHr = s.swapChain->GetBuffer(0, IID_PPV_ARGS(&dxgiSurface));
  if (SUCCEEDED(bufHr)) {
    D2D1_BITMAP_PROPERTIES1 props = D2D1::BitmapProperties1(
        D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), s.dpi,
        s.dpi);
    HRESULT bmpHr = s.dc->CreateBitmapFromDxgiSurface(dxgiSurface, props, &s.bmp);
    release(dxgiSurface);
    if (FAILED(bmpHr) && isDeviceLostHr(bmpHr)) {
      discardDeviceResources("popup_create_bmp_failed", bmpHr, true);
      return;
    }
  } else if (isDeviceLostHr(bufHr)) {
    discardDeviceResources("popup_get_buffer_failed", bufHr, true);
    return;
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
    ++g->consecutivePopupPaintFailures;
    discardDeviceResources("popup_end_draw_failed", hr, true);
    if (g->consecutivePopupPaintFailures <= 3) {
      InvalidateRect(s.hwnd, nullptr, FALSE);
      if (g->hwnd) InvalidateRect(g->hwnd, nullptr, FALSE);
    }
    return false;
  }
  HRESULT presentHr = s.swapChain->Present(0, 0);
  if (FAILED(presentHr) && presentHr != DXGI_STATUS_OCCLUDED) {
    ++g->consecutivePopupPaintFailures;
    discardDeviceResources("popup_present_failed", presentHr, true);
    if (g->consecutivePopupPaintFailures <= 3) {
      InvalidateRect(s.hwnd, nullptr, FALSE);
      if (g->hwnd) InvalidateRect(g->hwnd, nullptr, FALSE);
    }
    return false;
  }
  g->consecutivePopupPaintFailures = 0;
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
  g->offlineDialogOpen = false;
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
  g->offlineDialogOpen = false;
  if (g->settingsOpen) closeSettings();
  g->popupReturnToTray = returnToTray;
  g->popupHot = kExpHitNone;
  g->popupDown = kExpHitNone;
  g->popupSelected = std::clamp(g->popupSelected, 0, kExportOptionCount - 1);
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
  if (g->popupSelected != idx) {
    g->popupSelected = idx;
    saveHotkeySettings();
  }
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
  // SAVE-01: background clipboard hotkey must NEVER silently overwrite unsaved user edits!
  if (hasUnsavedTableEdits()) {
    showMainWindow();
    if (!confirmDiscardOrSaveUnsaved(L"识别剪贴板新图片")) return;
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
    const wchar_t* bgInfo = L"正在识别剪贴板图片，完成后将弹出导出选项…";
    if (g->backgroundAction == kBgActionCopyTsv) {
      bgInfo = L"正在识别剪贴板图片，完成后将自动复制表格 (TSV)…";
    } else if (g->backgroundAction == kBgActionSendToWps) {
      bgInfo = L"正在识别剪贴板图片，完成后将自动写入 WPS…";
    }
    setInfoBar(InfoSeverity::Info, bgInfo);
  }
}

// ---------------------------------------------------------------------------
// Commands & Interactions
// ---------------------------------------------------------------------------
void syncActiveTableFromWorkingGrid() {
  if (!g) return;
  tr::table_edit::ensureRectangular(g->grid, g->spans);
  ensureWorkingMetaAligned();
  syncConfAndBoxesFromMeta();
  if (g->activeTable >= 0 && g->activeTable < (int)g->tables.size()) {
    tr::TableResult& tbl = g->tables[(size_t)g->activeTable];
    tbl.grid = g->grid;
    tbl.spans = g->spans;
    tbl.aligns = g->aligns;
    tbl.cellConf = g->cellConf;
    tbl.cellBoxes = g->cellBoxes;
    tbl.colPx.assign(g->rawColPx.begin(), g->rawColPx.end());
    tbl.rowPx.assign(g->rawRowPx.begin(), g->rawRowPx.end());
    if (g->tableMetas.size() <= (size_t)g->activeTable) {
      g->tableMetas.resize((size_t)g->activeTable + 1);
    }
    g->tableMetas[(size_t)g->activeTable] = g->cellMeta;
    g->sheetLayout =
        tr::SheetLayout::autoFit(tbl.grid, &tbl.spans, g->xlsxVisualStyle, &tbl.colPx, &tbl.rowPx);
  }
  recomputeProofreadSignals();
  recomputeColumnWidths();
}

void ensureCellVisible(int r, int c);
void cancelCellEdit();
void updateImeWindowPosition();

tr::table_edit::TableSnapshot captureTableSnapshot() {
  tr::table_edit::TableSnapshot snap;
  if (!g) return snap;
  ensureWorkingMetaAligned();
  snap.grid = g->grid;
  snap.spans = g->spans;
  snap.aligns = g->aligns;
  snap.meta = g->cellMeta;
  snap.rawColPx = g->rawColPx;
  snap.rawRowPx = g->rawRowPx;
  snap.selRow = g->selRow;
  snap.selCol = g->selCol;
  snap.selEndRow = g->selEndRow;
  snap.selEndCol = g->selEndCol;
  return snap;
}

bool tableContentMatchesSnapshot(const tr::table_edit::TableSnapshot& snap) {
  if (!g) return true;
  if (g->grid != snap.grid) return false;
  if (g->aligns != snap.aligns) return false;
  if (!snap.meta.empty() && g->cellMeta != snap.meta) return false;
  if (g->spans.size() != snap.spans.size()) return false;
  for (size_t r = 0; r < g->spans.size(); ++r) {
    if (g->spans[r].size() != snap.spans[r].size()) return false;
    for (size_t c = 0; c < g->spans[r].size(); ++c) {
      const tr::CellSpan& a = g->spans[r][c];
      const tr::CellSpan& b = snap.spans[r][c];
      if (a.rowspan != b.rowspan || a.colspan != b.colspan ||
          a.anchorRow != b.anchorRow || a.anchorCol != b.anchorCol) {
        return false;
      }
    }
  }
  if (g->rawColPx.size() != snap.rawColPx.size()) return false;
  for (size_t i = 0; i < g->rawColPx.size(); ++i) {
    if (std::fabs(g->rawColPx[i] - snap.rawColPx[i]) > 0.5f) return false;
  }
  if (g->rawRowPx.size() != snap.rawRowPx.size()) return false;
  for (size_t i = 0; i < g->rawRowPx.size(); ++i) {
    if (std::fabs(g->rawRowPx[i] - snap.rawRowPx[i]) > 0.5f) return false;
  }
  return true;
}

bool canResetActiveTable() {
  if (!g || g->grid.empty()) return false;
  if (g->activeTable < 0 || g->activeTable >= (int)g->tableHistories.size()) return false;
  const AppState::TableEditHistory& hist = g->tableHistories[(size_t)g->activeTable];
  if (!hist.hasOriginal) return false;
  return !tableContentMatchesSnapshot(hist.original);
}

void pushTableUndo() {
  if (!g || g->grid.empty()) return;
  g->tableUndoStack.push_back(captureTableSnapshot());
  if (g->tableUndoStack.size() > 80) {
    g->tableUndoStack.erase(g->tableUndoStack.begin());
  }
  g->tableRedoStack.clear();
  syncControlStates();
}

void applyTableSnapshot(const tr::table_edit::TableSnapshot& snap) {
  g->grid = snap.grid;
  g->spans = snap.spans;
  g->aligns = snap.aligns;
  g->cellMeta = snap.meta;
  g->rawColPx = snap.rawColPx;
  g->rawRowPx = snap.rawRowPx;
  g->selRow = snap.selRow;
  g->selCol = snap.selCol;
  g->selEndRow = snap.selEndRow;
  g->selEndCol = snap.selEndCol;
  syncActiveTableFromWorkingGrid();
  markWorkspaceDirty();
  if (!g->grid.empty() && !g->colWidths.empty()) {
    if (g->selRow >= 0 && g->selCol >= 0) {
      g->selRow = std::clamp(g->selRow, 0, (int)g->grid.size() - 1);
      g->selCol = std::clamp(g->selCol, 0, (int)g->colWidths.size() - 1);
      g->selEndRow = std::clamp(g->selEndRow, 0, (int)g->grid.size() - 1);
      g->selEndCol = std::clamp(g->selEndCol, 0, (int)g->colWidths.size() - 1);
      ensureCellVisible(g->selRow, g->selCol);
    }
  }
  syncControlStates();
  InvalidateRect(g->hwnd, nullptr, FALSE);
}

void undoTableEdit() {
  if (!g || g->busy || g->tableUndoStack.empty()) return;
  if (g->cellEditing) cancelCellEdit();
  g->tableRedoStack.push_back(captureTableSnapshot());
  tr::table_edit::TableSnapshot prev = std::move(g->tableUndoStack.back());
  g->tableUndoStack.pop_back();
  applyTableSnapshot(prev);
  std::wstring msg = L"已撤销上一步表格修改";
  if (!g->tableUndoStack.empty()) {
    msg += L"（还可撤销 " + std::to_wstring(g->tableUndoStack.size()) + L" 步）";
  }
  msg += L"。";
  setInfoBar(InfoSeverity::Info, msg);
}

void redoTableEdit() {
  if (!g || g->busy || g->tableRedoStack.empty()) return;
  if (g->cellEditing) cancelCellEdit();
  g->tableUndoStack.push_back(captureTableSnapshot());
  tr::table_edit::TableSnapshot next = std::move(g->tableRedoStack.back());
  g->tableRedoStack.pop_back();
  applyTableSnapshot(next);
  std::wstring msg = L"已重做表格修改";
  if (!g->tableRedoStack.empty()) {
    msg += L"（还可重做 " + std::to_wstring(g->tableRedoStack.size()) + L" 步）";
  }
  msg += L"。";
  setInfoBar(InfoSeverity::Info, msg);
}

void resetActiveTableEdits() {
  if (!g || g->busy) return;
  if (g->cellEditing) cancelCellEdit();
  if (!canResetActiveTable()) return;
  const tr::table_edit::TableSnapshot orig = g->tableHistories[(size_t)g->activeTable].original;
  pushTableUndo();
  applyTableSnapshot(orig);
  setInfoBar(InfoSeverity::Info, L"已还原为初始识别结果（可按 Ctrl+Z 撤销）。");
}

void pushCellTextUndo() {
  if (!g || !g->cellEditing) return;
  if (!g->cellEditUndoStack.empty() && g->cellEditUndoStack.back().text == g->editText) {
    return;
  }
  g->cellEditUndoStack.push_back(
      AppState::CellTextState{g->editText, g->editCaret, g->editSelAnchor});
  if (g->cellEditUndoStack.size() > 50) {
    g->cellEditUndoStack.erase(g->cellEditUndoStack.begin());
  }
  g->cellEditRedoStack.clear();
}

void undoCellTextEdit() {
  if (!g || !g->cellEditing) return;
  if (!g->cellEditUndoStack.empty()) {
    g->cellEditRedoStack.push_back(
        AppState::CellTextState{g->editText, g->editCaret, g->editSelAnchor});
    AppState::CellTextState prev = std::move(g->cellEditUndoStack.back());
    g->cellEditUndoStack.pop_back();
    g->editText = std::move(prev.text);
    g->editCaret = std::clamp(prev.caret, 0, (int)g->editText.size());
    g->editSelAnchor = std::clamp(prev.selAnchor, 0, (int)g->editText.size());
    g->caretPhase = true;
    updateImeWindowPosition();
    InvalidateRect(g->hwnd, nullptr, FALSE);
    return;
  }
  if (g->editText != g->editOriginalText) {
    g->cellEditRedoStack.push_back(
        AppState::CellTextState{g->editText, g->editCaret, g->editSelAnchor});
    g->editText = g->editOriginalText;
    g->editCaret = g->editSelAnchor = (int)g->editText.size();
    g->caretPhase = true;
    updateImeWindowPosition();
    InvalidateRect(g->hwnd, nullptr, FALSE);
    return;
  }
  // Nothing modified inside this cell yet: exit edit mode and undo the previous table change.
  cancelCellEdit();
  undoTableEdit();
}

void redoCellTextEdit() {
  if (!g || !g->cellEditing || g->cellEditRedoStack.empty()) return;
  g->cellEditUndoStack.push_back(
      AppState::CellTextState{g->editText, g->editCaret, g->editSelAnchor});
  AppState::CellTextState next = std::move(g->cellEditRedoStack.back());
  g->cellEditRedoStack.pop_back();
  g->editText = std::move(next.text);
  g->editCaret = std::clamp(next.caret, 0, (int)g->editText.size());
  g->editSelAnchor = std::clamp(next.selAnchor, 0, (int)g->editText.size());
  g->caretPhase = true;
  updateImeWindowPosition();
  InvalidateRect(g->hwnd, nullptr, FALSE);
}

void ensureCellVisible(int r, int c) {
  if (!g || g->grid.empty() || g->colWidths.empty()) return;
  r = std::clamp(r, 0, (int)g->grid.size() - 1);
  c = std::clamp(c, 0, (int)g->colWidths.size() - 1);
  TableMetrics tm = computeTableMetrics(g->layout.tableBody);
  if (r + 1 < (int)tm.rowY.size() && c + 1 < (int)tm.colX.size()) {
    const float cellTop = tm.rowY[(size_t)r];
    const float cellBot = tm.rowY[(size_t)(r + 1)];
    const float cellLeft = tm.colX[(size_t)c];
    const float cellRight = tm.colX[(size_t)(c + 1)];
    if (cellTop < g->scrollY) g->scrollY = cellTop;
    else if (cellBot > g->scrollY + tm.viewH) g->scrollY = cellBot - tm.viewH;
    if (cellLeft < g->scrollX) g->scrollX = cellLeft;
    else if (cellRight > g->scrollX + tm.viewW) g->scrollX = cellRight - tm.viewW;
    g->scrollX = std::clamp(g->scrollX, 0.0f, tm.maxScrollX);
    g->scrollY = std::clamp(g->scrollY, 0.0f, tm.maxScrollY);
  }
}

void updateImeWindowPosition() {
  if (!g || !g->hwnd || !g->cellEditing) return;
  HIMC himc = ImmGetContext(g->hwnd);
  if (!himc) return;
  float scale = g->dpi / 96.0f;
  float dipX = 0.0f, dipY = 0.0f;
  if (g->cellEditInFormulaBar) {
    const D2D1_RECT_F& inp = g->layout.tableFormulaInput;
    int cs = 0, cl = 0, cd = 0;
    std::wstring disp = cellEditorDisplayText(cs, cl, cd);
    std::wstring flat = disp.substr(0, (size_t)std::clamp(cd, 0, (int)disp.size()));
    for (wchar_t& ch : flat) {
      if (ch == L'\r' || ch == L'\n') ch = L'\x21B5';
    }
    dipX = std::clamp(inp.left + 8.0f - g->formulaScrollX + textWidth(flat, g->fmtBody),
                      inp.left + 8.0f, inp.right - 8.0f);
    dipY = inp.bottom;
  } else {
    const D2D1_RECT_F& body = g->layout.tableBody;
    TableMetrics tm = computeTableMetrics(body);
    if (g->editRow >= 0 && g->editRow + 1 < (int)tm.rowY.size() &&
        g->editCol >= 0 && g->editCol + 1 < (int)tm.colX.size()) {
      dipX = body.left + kGridGutterW - g->scrollX + tm.colX[(size_t)g->editCol] + 8.0f;
      dipY = body.top + kGridColHeaderH - g->scrollY + tm.rowY[(size_t)(g->editRow + 1)];
    }
  }
  COMPOSITIONFORM cf{};
  cf.dwStyle = CFS_POINT;
  cf.ptCurrentPos.x = (LONG)std::lround(dipX * scale);
  cf.ptCurrentPos.y = (LONG)std::lround(dipY * scale);
  ImmSetCompositionWindow(himc, &cf);
  CANDIDATEFORM cand{};
  cand.dwIndex = 0;
  cand.dwStyle = CFS_CANDIDATEPOS;
  cand.ptCurrentPos = cf.ptCurrentPos;
  ImmSetCandidateWindow(himc, &cand);
  ImmReleaseContext(g->hwnd, himc);
}

int computeFormulaBarCaretAtX(float dipX) {
  const D2D1_RECT_F& inp = g->layout.tableFormulaInput;
  std::wstring flat = g->editText;
  for (wchar_t& ch : flat) {
    if (ch == L'\r' || ch == L'\n') ch = L'\x21B5';
  }
  const float localX = dipX - (inp.left + 8.0f) + g->formulaScrollX;
  int best = 0;
  float bestDist = 1e9f;
  for (int k = 0; k <= (int)flat.size(); ++k) {
    float d = std::fabs(textWidth(flat.substr(0, (size_t)k), g->fmtBody) - localX);
    if (d < bestDist) {
      bestDist = d;
      best = k;
    }
  }
  return best;
}

int computeInlineEditorCaretAtPoint(D2D1_POINT_2F dp) {
  if (!g || !g->dwrite || !g->cellEditing) return (int)g->editText.size();
  const D2D1_RECT_F& edRect = g->activeCellEditorRect;
  if (edRect.right <= edRect.left) return (int)g->editText.size();
  TableMetrics tm = computeTableMetrics(g->layout.tableBody);
  const float padX = std::clamp(7.0f * tm.zoom, 3.0f, 16.0f);
  const float padY = std::clamp(3.0f * tm.zoom, 2.0f, 8.0f);
  D2D1_RECT_F textArea = D2D1::RectF(edRect.left + padX, edRect.top + padY,
                                     edRect.right - padX, edRect.bottom - padY);
  IDWriteTextFormat* fmt =
      g->fmtCellZoom ? g->fmtCellZoom : (g->fmtCellWrap ? g->fmtCellWrap : g->fmtBody);
  IDWriteTextLayout* layout = nullptr;
  const float layW = std::max(1.0f, textArea.right - textArea.left);
  const float layH = std::max(1.0f, textArea.bottom - textArea.top);
  if (FAILED(g->dwrite->CreateTextLayout(g->editText.c_str(), (UINT32)g->editText.size(), fmt,
                                         layW, layH, &layout))) {
    return (int)g->editText.size();
  }
  layout->SetWordWrapping(DWRITE_WORD_WRAPPING_WRAP);
  layout->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
  layout->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
  BOOL isTrailing = FALSE, isInside = FALSE;
  DWRITE_HIT_TEST_METRICS htm{};
  int pos = (int)g->editText.size();
  if (SUCCEEDED(layout->HitTestPoint(dp.x - textArea.left, dp.y - textArea.top,
                                     &isTrailing, &isInside, &htm))) {
    pos = (int)htm.textPosition + (isTrailing ? 1 : 0);
  }
  layout->Release();
  return std::clamp(pos, 0, (int)g->editText.size());
}

void beginCellEdit(int r, int c, bool clearFirst, bool inFormulaBar, int caretPos = -1) {
  if (!g || g->busy || g->grid.empty() || g->colWidths.empty()) return;
  r = std::clamp(r, 0, (int)g->grid.size() - 1);
  c = std::clamp(c, 0, (int)g->colWidths.size() - 1);
  tr::table_edit::resolveAnchor(g->spans, r, c);
  if (r < 0 || r >= (int)g->grid.size() || c < 0 || c >= (int)g->grid[(size_t)r].size()) return;

  if (g->focusEdit >= 0) {
    g->controls[(size_t)g->focusEdit].focused = false;
    g->focusEdit = -1;
  }

  g->selRow = r;
  g->selCol = c;
  g->selEndRow = r;
  g->selEndCol = c;
  ensureCellVisible(r, c);

  g->cellEditing = true;
  g->cellEditInFormulaBar = inFormulaBar;
  g->editRow = r;
  g->editCol = c;
  g->editOriginalText = utf8ToWide(g->grid[(size_t)r][(size_t)c]);
  g->editText = clearFirst ? L"" : g->editOriginalText;
  g->imeCompStr.clear();
  g->cellEditUndoStack.clear();
  g->cellEditRedoStack.clear();
  int pos = (caretPos >= 0) ? std::clamp(caretPos, 0, (int)g->editText.size())
                            : (int)g->editText.size();
  g->editCaret = pos;
  g->editSelAnchor = pos;
  g->editDraggingText = false;
  g->caretPhase = true;
  SetTimer(g->hwnd, kCaretTimerId, 530, nullptr);
  SetFocus(g->hwnd);
  updateImeWindowPosition();
  InvalidateRect(g->hwnd, nullptr, FALSE);
}

void commitCellEdit(bool pushUndo) {
  if (!g || !g->cellEditing) return;
  const int r = g->editRow;
  const int c = g->editCol;
  std::wstring finalText = g->editText;
  const bool changed = (finalText != g->editOriginalText);
  g->cellEditing = false;
  g->cellEditInFormulaBar = false;
  g->editRow = g->editCol = -1;
  g->imeCompStr.clear();
  g->cellEditUndoStack.clear();
  g->cellEditRedoStack.clear();
  g->editDraggingText = false;
  KillTimer(g->hwnd, kCaretTimerId);

  if (changed && r >= 0 && r < (int)g->grid.size() && c >= 0 &&
      c < (int)g->grid[(size_t)r].size()) {
    if (pushUndo) pushTableUndo();
    const std::string newVal = wideToUtf8(finalText);
    g->grid[(size_t)r][(size_t)c] = newVal;
    ensureWorkingMetaAligned();
    // REV-02: NEVER overwrite raw modelConf with 1.0! Keep modelConf read-only, record user edit,
    // invalidate any prior verification on old text, and preserve independent SUM/rule warnings.
    if (r < (int)g->cellMeta.size() && c < (int)g->cellMeta[(size_t)r].size()) {
      g->cellMeta[(size_t)r][(size_t)c].onTextModified(newVal);
    }
    syncActiveTableFromWorkingGrid();
    markWorkspaceDirty();
    syncControlStates();
    layoutUI();
  }
  InvalidateRect(g->hwnd, nullptr, FALSE);
}

void cancelCellEdit() {
  if (!g || !g->cellEditing) return;
  g->cellEditing = false;
  g->cellEditInFormulaBar = false;
  g->editRow = g->editCol = -1;
  g->editText.clear();
  g->editOriginalText.clear();
  g->imeCompStr.clear();
  g->cellEditUndoStack.clear();
  g->cellEditRedoStack.clear();
  g->editDraggingText = false;
  KillTimer(g->hwnd, kCaretTimerId);
  InvalidateRect(g->hwnd, nullptr, FALSE);
}

void editTableCell(int r, int c) {
  beginCellEdit(r, c, /*clearFirst=*/false, /*inFormulaBar=*/false, -1);
}

bool cellEditHasSelection() {
  return g && g->cellEditing && g->editSelAnchor != g->editCaret;
}

std::wstring cellEditSelectedText() {
  if (!cellEditHasSelection()) return L"";
  int a = std::clamp(std::min(g->editSelAnchor, g->editCaret), 0, (int)g->editText.size());
  int b = std::clamp(std::max(g->editSelAnchor, g->editCaret), 0, (int)g->editText.size());
  return g->editText.substr((size_t)a, (size_t)(b - a));
}

void cellEditDeleteSelected() {
  if (!cellEditHasSelection()) return;
  int a = std::clamp(std::min(g->editSelAnchor, g->editCaret), 0, (int)g->editText.size());
  int b = std::clamp(std::max(g->editSelAnchor, g->editCaret), 0, (int)g->editText.size());
  g->editText.erase((size_t)a, (size_t)(b - a));
  g->editCaret = g->editSelAnchor = a;
}

void cellEditReplaceSelection(const std::wstring& insertText) {
  if (!g || !g->cellEditing) return;
  if (g->editSelAnchor != g->editCaret) cellEditDeleteSelected();
  int pos = std::clamp(g->editCaret, 0, (int)g->editText.size());
  g->editText.insert((size_t)pos, insertText);
  g->editCaret = g->editSelAnchor = pos + (int)insertText.size();
  g->caretPhase = true;
  updateImeWindowPosition();
  InvalidateRect(g->hwnd, nullptr, FALSE);
}

void cellEditMoveCaret(int newPos, bool extendSel) {
  if (!g || !g->cellEditing) return;
  newPos = std::clamp(newPos, 0, (int)g->editText.size());
  g->editCaret = newPos;
  if (!extendSel) g->editSelAnchor = newPos;
  g->caretPhase = true;
  updateImeWindowPosition();
  InvalidateRect(g->hwnd, nullptr, FALSE);
}

void jumpToNextSuspiciousCell(bool reverse = false) {
  if (!g || g->grid.empty()) return;
  if (g->cellEditing) commitCellEdit();
  recomputeProofreadSignals();
  const auto& rep = g->activeProofreadReport;
  if (rep.flagged.empty()) {
    // REV-01: Conservative, truthful coverage summary — NEVER falsely claims "all good" when
    // cells are unscored (-1) or 0 SUM checks applied.
    const std::string sumUtf8 = tr::proofread::formatSheetSummaryUtf8(
        rep, g->workbookSuspiciousCount, static_cast<int>(g->tables.size()));
    setInfoBar(rep.unscoredCells > 0 ? InfoSeverity::Info : InfoSeverity::Success,
               utf8ToWide(sumUtf8));
    return;
  }

  int ar = g->selRow, ac = g->selCol;
  if (ar >= 0 && ac >= 0) tr::table_edit::resolveAnchor(g->spans, ar, ac);
  const int targetIdx = tr::proofread::findNextFlaggedIndex(rep, ar, ac, reverse);
  if (targetIdx < 0 || targetIdx >= (int)rep.flagged.size()) return;

  const auto& item = rep.flagged[(size_t)targetIdx];
  g->selRow = g->selEndRow = item.row;
  g->selCol = g->selEndCol = item.col;
  ensureCellVisible(item.row, item.col);

  const std::wstring ref = utf8ToWide(tr::ooxml::colName(item.col)) + std::to_wstring(item.row + 1);
  std::wstring joinedReasons;
  for (size_t i = 0; i < item.reasons.size(); ++i) {
    if (i > 0) joinedReasons += L"；";
    joinedReasons += utf8ToWide(item.reasons[i]);
  }
  std::wstring msg = L"待复核 (" + std::to_wstring(targetIdx + 1) + L"/" +
                     std::to_wstring(rep.flagged.size()) + L") " + ref + L"：" + joinedReasons +
                     L"（F8 下一处 · Shift+F8 上一处 · Ctrl+Shift+Space 标记已核对）。";
  setInfoBar(InfoSeverity::Warning, msg);
  InvalidateRect(g->hwnd, nullptr, FALSE);
}

void verifySelectedCells() {
  if (!g || g->busy || g->grid.empty()) return;
  if (g->cellEditing) commitCellEdit();
  int r1 = -1, c1 = -1, r2 = -1, c2 = -1;
  if (!getSelectionBounds(r1, c1, r2, c2)) return;
  pushTableUndo();
  ensureWorkingMetaAligned();
  bool any = false;
  for (int r = r1; r <= r2; ++r) {
    for (int c = c1; c <= c2; ++c) {
      if (gridSpanAt(r, c).anchorRow >= 0) continue;
      const std::string& val = (c < (int)g->grid[(size_t)r].size()) ? g->grid[(size_t)r][(size_t)c] : "";
      if (!g->cellMeta[(size_t)r][(size_t)c].isVerificationValidFor(val)) {
        g->cellMeta[(size_t)r][(size_t)c].markVerified(val, g->currentWorkspaceRev + 1);
        any = true;
      }
    }
  }
  if (!any) {
    if (!g->tableUndoStack.empty()) g->tableUndoStack.pop_back();
    return;
  }
  syncActiveTableFromWorkingGrid();
  markWorkspaceDirty();
  syncControlStates();
  setInfoBar(InfoSeverity::Success, L"已将 " + formatSelectionCoord() + L" 标记为「人工已核对」（原始置信度保留）。");
  InvalidateRect(g->hwnd, nullptr, FALSE);
}

void toggleForceTextSelectedCells() {
  if (!g || g->busy || g->grid.empty()) return;
  if (g->cellEditing) commitCellEdit();
  int r1 = -1, c1 = -1, r2 = -1, c2 = -1;
  if (!getSelectionBounds(r1, c1, r2, c2)) return;
  ensureWorkingMetaAligned();
  const bool nextVal = !g->cellMeta[(size_t)r1][(size_t)c1].userForceText;
  pushTableUndo();
  for (int r = r1; r <= r2; ++r) {
    for (int c = c1; c <= c2; ++c) {
      if (gridSpanAt(r, c).anchorRow >= 0) continue;
      g->cellMeta[(size_t)r][(size_t)c].userForceText = nextVal;
    }
  }
  syncActiveTableFromWorkingGrid();
  markWorkspaceDirty();
  setInfoBar(InfoSeverity::Info,
             formatSelectionCoord() + (nextVal ? L" 已设为「始终按文本导出」。" : L" 已取消强制文本锁定。"));
  InvalidateRect(g->hwnd, nullptr, FALSE);
}

void toggleManualFlagSelectedCells() {
  if (!g || g->busy || g->grid.empty()) return;
  if (g->cellEditing) commitCellEdit();
  int r1 = -1, c1 = -1, r2 = -1, c2 = -1;
  if (!getSelectionBounds(r1, c1, r2, c2)) return;
  ensureWorkingMetaAligned();
  const bool nextVal = !g->cellMeta[(size_t)r1][(size_t)c1].flaggedManual;
  pushTableUndo();
  for (int r = r1; r <= r2; ++r) {
    for (int c = c1; c <= c2; ++c) {
      if (gridSpanAt(r, c).anchorRow >= 0) continue;
      g->cellMeta[(size_t)r][(size_t)c].flaggedManual = nextVal;
    }
  }
  syncActiveTableFromWorkingGrid();
  markWorkspaceDirty();
  syncControlStates();
  setInfoBar(InfoSeverity::Info,
             formatSelectionCoord() + (nextVal ? L" 已标记为「待确认」。" : L" 已取消待确认标记。"));
  InvalidateRect(g->hwnd, nullptr, FALSE);
}

void revertSelectedCellToOriginal() {
  if (!g || g->busy || g->grid.empty()) return;
  if (g->cellEditing) cancelCellEdit();
  if (g->activeTable < 0 || g->activeTable >= (int)g->tableHistories.size() ||
      !g->tableHistories[(size_t)g->activeTable].hasOriginal) {
    return;
  }
  int r = g->selRow, c = g->selCol;
  if (r < 0 || c < 0) return;
  tr::table_edit::resolveAnchor(g->spans, r, c);
  const auto& orig = g->tableHistories[(size_t)g->activeTable].original;
  if (r >= (int)orig.grid.size() || c >= (int)orig.grid[(size_t)r].size()) {
    setInfoBar(InfoSeverity::Warning, L"表格行列结构已变更，当前单元格坐标无法直接对应初始原文。");
    return;
  }
  pushTableUndo();
  g->grid[(size_t)r][(size_t)c] = orig.grid[(size_t)r][(size_t)c];
  ensureWorkingMetaAligned();
  if (r < (int)orig.meta.size() && c < (int)orig.meta[(size_t)r].size()) {
    g->cellMeta[(size_t)r][(size_t)c] = orig.meta[(size_t)r][(size_t)c];
  }
  syncActiveTableFromWorkingGrid();
  markWorkspaceDirty();
  setInfoBar(InfoSeverity::Info, L"已将 " + formatSelectionCoord() + L" 还原为初始识别内容。");
  InvalidateRect(g->hwnd, nullptr, FALSE);
}

void exportAnonymizedExceptionCsvDialog() {
  if (!g || g->tables.empty()) return;
  if (g->cellEditing) commitCellEdit();
  std::vector<tr::proofread::SheetProofreadInput> ins;
  ins.reserve(g->tables.size());
  for (size_t i = 0; i < g->tables.size(); ++i) {
    tr::proofread::SheetProofreadInput si;
    si.sheetIdx = static_cast<int>(i);
    si.sheetName = g->tables[i].sheetName;
    si.grid = &g->tables[i].grid;
    si.spans = &g->tables[i].spans;
    if (i < g->tableMetas.size() && !g->tableMetas[i].empty()) si.meta = &g->tableMetas[i];
    else si.legacyConf = &g->tables[i].cellConf;
    ins.push_back(si);
  }
  const auto wbRep = tr::proofread::analyzeWorkbook(ins);
  const std::string anonId =
      g->activeSourceFingerprint.empty() ? "clipboard_doc" : g->activeSourceFingerprint;
  const std::string csv =
      tr::proofread::exportAnonymizedExceptionCsv(wbRep, anonId, g->currentWorkspaceRev);

  IFileSaveDialog* dlg = nullptr;
  if (FAILED(CoCreateInstance(CLSID_FileSaveDialog, nullptr, CLSCTX_INPROC_SERVER,
                              IID_PPV_ARGS(&dlg)))) {
    return;
  }
  COMDLG_FILTERSPEC filters[] = {{L"匿名复核异常清单 (*.csv)", L"*.csv"}};
  dlg->SetTitle(L"导出匿名复核异常清单（不含敏感原文）");
  dlg->SetFileTypes(1, filters);
  dlg->SetDefaultExtension(L"csv");
  dlg->SetFileName(L"proofread_exceptions.csv");
  if (SUCCEEDED(dlg->Show(g->hwnd))) {
    IShellItem* item = nullptr;
    if (SUCCEEDED(dlg->GetResult(&item))) {
      PWSTR path = nullptr;
      if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) {
        std::wstring err;
        if (tr::atomic_io::writeFileBytesAtomic(wideToUtf8(path), csv.data(), csv.size(), {}, &err)) {
          setInfoBar(InfoSeverity::Success, L"已导出匿名异常清单（不含原文）：" + fileNameFromPath(path));
        } else {
          setInfoBar(InfoSeverity::Error, L"导出异常清单失败：" + err);
        }
        CoTaskMemFree(path);
      }
      release(item);
    }
  }
  release(dlg);
}

void moveSelectionBy(int dr, int dc, bool extendSel) {
  if (!g || g->grid.empty() || g->colWidths.empty()) return;
  const int rows = (int)g->grid.size();
  const int cols = (int)g->colWidths.size();
  if (g->selRow < 0 || g->selCol < 0) {
    g->selRow = g->selCol = g->selEndRow = g->selEndCol = 0;
    ensureCellVisible(0, 0);
    InvalidateRect(g->hwnd, nullptr, FALSE);
    return;
  }
  if (extendSel) {
    int er = (g->selEndRow >= 0 && g->selEndRow < rows) ? g->selEndRow : g->selRow;
    int ec = (g->selEndCol >= 0 && g->selEndCol < cols) ? g->selEndCol : g->selCol;
    er = std::clamp(er + dr, 0, rows - 1);
    ec = std::clamp(ec + dc, 0, cols - 1);
    g->selEndRow = er;
    g->selEndCol = ec;
    ensureCellVisible(er, ec);
  } else {
    int nr = g->selRow;
    int nc = g->selCol;
    tr::CellSpan cur = gridSpanAt(nr, nc);
    if (dr > 0) nr = std::min(rows - 1, nr + std::max(1, cur.rowspan) + (dr - 1));
    else if (dr < 0) nr = std::max(0, nr + dr);
    if (dc > 0) nc = std::min(cols - 1, nc + std::max(1, cur.colspan) + (dc - 1));
    else if (dc < 0) nc = std::max(0, nc + dc);
    tr::table_edit::resolveAnchor(g->spans, nr, nc);
    g->selRow = g->selEndRow = nr;
    g->selCol = g->selEndCol = nc;
    ensureCellVisible(nr, nc);
  }
  InvalidateRect(g->hwnd, nullptr, FALSE);
}

std::wstring readClipboardUnicodeText() {
  std::wstring clip;
  if (!g || !OpenClipboard(g->hwnd)) return clip;
  if (HANDLE h = GetClipboardData(CF_UNICODETEXT)) {
    if (auto* p = (const wchar_t*)GlobalLock(h)) {
      clip = p;
      GlobalUnlock(h);
    }
  }
  CloseClipboard();
  return clip;
}

bool copySelectionToClipboard() {
  if (!g || g->grid.empty()) return false;
  int r1 = -1, c1 = -1, r2 = -1, c2 = -1;
  if (!getSelectionBounds(r1, c1, r2, c2)) {
    return copyTableAsTsv();
  }
  // Single cell (or single merged cell): copy clean plain text
  tr::CellSpan sp0 = gridSpanAt(r1, c1);
  const bool isSingle = (r1 + std::max(1, sp0.rowspan) - 1 == r2 &&
                         c1 + std::max(1, sp0.colspan) - 1 == c2);
  if (isSingle) {
    std::wstring text = utf8ToWide(g->grid[(size_t)r1][(size_t)c1]);
    if (text.empty()) {
      setInfoBar(InfoSeverity::Info, L"所选单元格为空。");
      return false;
    }
    if (copyTextToClipboard(text)) {
      setInfoBar(InfoSeverity::Success, L"已复制单元格 " + formatSelectionCoord() + L" 内容。");
      return true;
    }
    setInfoBar(InfoSeverity::Error, L"复制失败：无法访问剪贴板。");
    return false;
  }

  // Multi-cell rectangular range: build Excel-compatible TSV + HTML table
  std::wstring tsv;
  std::string htmlBody = "<table>";
  for (int r = r1; r <= r2; ++r) {
    if (r > r1) tsv += L"\r\n";
    htmlBody += "<tr>";
    for (int c = c1; c <= c2; ++c) {
      if (c > c1) tsv += L"\t";
      tr::CellSpan sp = gridSpanAt(r, c);
      if (sp.anchorRow >= 0) continue;
      std::wstring cell = utf8ToWide(g->grid[(size_t)r][(size_t)c]);
      const bool needsQuotes =
          cell.find(L'\n') != std::wstring::npos || cell.find(L'\t') != std::wstring::npos ||
          cell.find(L'"') != std::wstring::npos;
      if (needsQuotes) {
        tsv.push_back(L'"');
        for (wchar_t ch : cell) {
          if (ch == L'"') tsv += L"\"\"";
          else if (ch != L'\r') tsv.push_back(ch);
        }
        tsv.push_back(L'"');
      } else {
        tsv += cell;
      }
      int rs = std::min(r2 - r + 1, std::max(1, sp.rowspan));
      int cs = std::min(c2 - c + 1, std::max(1, sp.colspan));
      htmlBody += "<td";
      if (rs > 1) htmlBody += " rowspan=\"" + std::to_string(rs) + "\"";
      if (cs > 1) htmlBody += " colspan=\"" + std::to_string(cs) + "\"";
      htmlBody += ">";
      for (char ch : g->grid[(size_t)r][(size_t)c]) {
        if (ch == '&') htmlBody += "&amp;";
        else if (ch == '<') htmlBody += "&lt;";
        else if (ch == '>') htmlBody += "&gt;";
        else if (ch == '\n') htmlBody += "<br>";
        else if (ch != '\r') htmlBody.push_back(ch);
      }
      htmlBody += "</td>";
    }
    htmlBody += "</tr>";
  }
  htmlBody += "</table>";

  // Wrap CF_HTML header
  std::string html;
  {
    const std::string pre = "<html><body><!--StartFragment-->";
    const std::string post = "<!--EndFragment--></body></html>";
    const std::string hdrTmpl =
        "Version:0.9\r\nStartHTML:0000000000\r\nEndHTML:0000000000\r\n"
        "StartFragment:0000000000\r\nEndFragment:0000000000\r\n";
    const size_t startHtml = hdrTmpl.size();
    const size_t startFrag = startHtml + pre.size();
    const size_t endFrag = startFrag + htmlBody.size();
    const size_t endHtml = endFrag + post.size();
    char hdr[160]{};
    std::snprintf(hdr, sizeof(hdr),
                  "Version:0.9\r\nStartHTML:%010zu\r\nEndHTML:%010zu\r\n"
                  "StartFragment:%010zu\r\nEndFragment:%010zu\r\n",
                  startHtml, endHtml, startFrag, endFrag);
    html = std::string(hdr) + pre + htmlBody + post;
  }

  if (copyTextToClipboard(tsv, html)) {
    setInfoBar(InfoSeverity::Success,
               L"已复制区域 " + formatSelectionCoord() + L"，可直接粘贴到 Excel / WPS。");
    return true;
  }
  setInfoBar(InfoSeverity::Error, L"复制失败：无法访问剪贴板。");
  return false;
}

void clearSelectedCells() {
  if (!g || g->busy || g->grid.empty()) return;
  int r1 = -1, c1 = -1, r2 = -1, c2 = -1;
  if (!getSelectionBounds(r1, c1, r2, c2)) return;
  bool anyNonEmpty = false;
  for (int r = r1; r <= r2; ++r) {
    for (int c = c1; c <= c2; ++c) {
      if (gridSpanAt(r, c).anchorRow >= 0) continue;
      if (!g->grid[(size_t)r][(size_t)c].empty()) {
        anyNonEmpty = true;
        break;
      }
    }
    if (anyNonEmpty) break;
  }
  if (!anyNonEmpty) return;
  pushTableUndo();
  for (int r = r1; r <= r2; ++r) {
    for (int c = c1; c <= c2; ++c) {
      if (gridSpanAt(r, c).anchorRow >= 0) continue;
      g->grid[(size_t)r][(size_t)c].clear();
    }
  }
  syncActiveTableFromWorkingGrid();
  InvalidateRect(g->hwnd, nullptr, FALSE);
}

void cutSelectionToClipboard() {
  if (!g || g->busy || g->grid.empty()) return;
  if (copySelectionToClipboard()) {
    clearSelectedCells();
    setInfoBar(InfoSeverity::Success, L"已剪切区域 " + formatSelectionCoord() + L"。");
  }
}

bool pasteClipboardToGrid() {
  if (!g || g->busy || g->grid.empty()) return false;
  std::wstring clip = readClipboardUnicodeText();
  if (clip.empty()) return false;
  auto parsed = tr::table_edit::parseTsvClipboard(clip);
  if (parsed.empty()) return false;

  int r1 = 0, c1 = 0, r2 = 0, c2 = 0;
  if (!getSelectionBounds(r1, c1, r2, c2)) {
    r1 = r2 = 0;
    c1 = c2 = 0;
  }

  pushTableUndo();
  tr::table_edit::ensureRectangular(g->grid, g->spans);
  ensureWorkingMetaAligned();

  const bool singleClipCell = (parsed.size() == 1 && parsed[0].size() == 1);
  if (singleClipCell && (r2 > r1 || c2 > c1)) {
    std::string val = wideToUtf8(parsed[0][0]);
    for (int r = r1; r <= r2; ++r) {
      for (int c = c1; c <= c2; ++c) {
        if (gridSpanAt(r, c).anchorRow >= 0) continue;
        g->grid[(size_t)r][(size_t)c] = val;
        g->cellMeta[(size_t)r][(size_t)c].onTextModified(val);
      }
    }
  } else {
    int pasteRows = (int)parsed.size();
    int pasteCols = 0;
    for (const auto& pr : parsed) pasteCols = std::max(pasteCols, (int)pr.size());
    int needRows = r1 + pasteRows;
    int needCols = c1 + pasteCols;
    if (needRows > (int)g->grid.size()) {
      const int oldR = (int)g->grid.size();
      const int oldC = tr::table_edit::gridCols(g->grid);
      tr::table_edit::insertRows(g->grid, g->spans, g->rawRowPx, oldR, needRows - oldR);
      tr::workspace::syncMetaInsertRows(g->cellMeta, oldR, oldC, oldR, needRows - oldR);
    }
    int curCols = tr::table_edit::gridCols(g->grid);
    if (needCols > curCols) {
      const int oldR = (int)g->grid.size();
      tr::table_edit::insertCols(g->grid, g->spans, g->rawColPx, curCols, needCols - curCols);
      tr::workspace::syncMetaInsertCols(g->cellMeta, oldR, curCols, curCols, needCols - curCols);
    }
    ensureWorkingMetaAligned();
    for (int dr = 0; dr < pasteRows; ++dr) {
      for (int dc = 0; dc < (int)parsed[(size_t)dr].size(); ++dc) {
        int rr = r1 + dr;
        int cc = c1 + dc;
        if (gridSpanAt(rr, cc).anchorRow >= 0) continue;
        const std::string val = wideToUtf8(parsed[(size_t)dr][(size_t)dc]);
        g->grid[(size_t)rr][(size_t)cc] = val;
        g->cellMeta[(size_t)rr][(size_t)cc].onTextModified(val);
      }
    }
    g->selRow = r1;
    g->selCol = c1;
    g->selEndRow = std::min((int)g->grid.size() - 1, r1 + pasteRows - 1);
    g->selEndCol = std::min(tr::table_edit::gridCols(g->grid) - 1, c1 + std::max(1, pasteCols) - 1);
  }
  syncActiveTableFromWorkingGrid();
  markWorkspaceDirty();
  setInfoBar(InfoSeverity::Success, L"已粘贴到 " + formatSelectionCoord() + L"。");
  InvalidateRect(g->hwnd, nullptr, FALSE);
  return true;
}

void mergeSelectedCells() {
  if (!g || g->busy || g->grid.empty()) return;
  int r1 = -1, c1 = -1, r2 = -1, c2 = -1;
  if (!getSelectionBounds(r1, c1, r2, c2)) return;
  if (!tr::table_edit::canMergeRange(g->grid, g->spans, r1, c1, r2, c2)) return;
  pushTableUndo();
  ensureWorkingMetaAligned();
  tr::table_edit::expandSelectionForMerges(g->grid, g->spans, r1, c1, r2, c2);
  float minConf = 2.0f;
  bool anyKnown = false;
  for (int r = r1; r <= r2; ++r) {
    for (int c = c1; c <= c2; ++c) {
      const float cf = g->cellMeta[(size_t)r][(size_t)c].modelConf;
      if (cf >= 0.0f) {
        minConf = std::min(minConf, cf);
        anyKnown = true;
      }
    }
  }
  if (tr::table_edit::mergeRange(g->grid, g->spans, r1, c1, r2, c2)) {
    auto mergedMeta = g->cellMeta[(size_t)r1][(size_t)c1];
    mergedMeta.modelConf = anyKnown ? minConf : -1.0f;
    mergedMeta.onTextModified(g->grid[(size_t)r1][(size_t)c1]);
    mergedMeta.origin.hasExactBox = false;
    mergedMeta.origin.transformNote = "merged_region";
    for (int r = r1; r <= r2; ++r) {
      for (int c = c1; c <= c2; ++c) {
        g->cellMeta[(size_t)r][(size_t)c] =
            (r == r1 && c == c1) ? mergedMeta : tr::proofread::CellProofreadMeta{};
      }
    }
    g->selRow = r1;
    g->selCol = c1;
    g->selEndRow = r2;
    g->selEndCol = c2;
    syncActiveTableFromWorkingGrid();
    markWorkspaceDirty();
    setInfoBar(InfoSeverity::Success, L"已合并单元格 " + formatSelectionCoord() + L"。");
    InvalidateRect(g->hwnd, nullptr, FALSE);
  }
}

void unmergeSelectedCells() {
  if (!g || g->busy || g->grid.empty()) return;
  int r1 = -1, c1 = -1, r2 = -1, c2 = -1;
  if (!getSelectionBounds(r1, c1, r2, c2)) return;
  if (!tr::table_edit::hasMergeInRange(g->spans, r1, c1, r2, c2)) return;
  pushTableUndo();
  if (tr::table_edit::unmergeRange(g->grid, g->spans, r1, c1, r2, c2)) {
    syncActiveTableFromWorkingGrid();
    markWorkspaceDirty();
    setInfoBar(InfoSeverity::Success, L"已取消合并 " + formatSelectionCoord() + L"。");
    InvalidateRect(g->hwnd, nullptr, FALSE);
  }
}

void alignSelectedCells(tr::CellAlign align) {
  if (!g || g->busy || g->grid.empty()) return;
  int r1 = -1, c1 = -1, r2 = -1, c2 = -1;
  if (!getSelectionBounds(r1, c1, r2, c2)) return;
  tr::table_edit::expandSelectionForMerges(g->grid, g->spans, r1, c1, r2, c2);
  pushTableUndo();
  if (tr::table_edit::setAlignRange(g->grid, g->spans, g->aligns, r1, c1, r2, c2, align)) {
    syncActiveTableFromWorkingGrid();
    markWorkspaceDirty();
    const wchar_t* label = (align == tr::CellAlign::Center)
                               ? L"居中对齐"
                               : (align == tr::CellAlign::Right ? L"右对齐" : L"左对齐");
    setInfoBar(InfoSeverity::Success,
               std::wstring(L"已将 ") + formatSelectionCoord() + L" 设为" + label + L"。");
    InvalidateRect(g->hwnd, nullptr, FALSE);
  } else {
    if (!g->tableUndoStack.empty()) g->tableUndoStack.pop_back();
    syncControlStates();
  }
}

void insertRowsAtSelection(bool below) {
  if (!g || g->busy || g->grid.empty()) return;
  int r1 = 0, c1 = 0, r2 = 0, c2 = 0;
  if (!getSelectionBounds(r1, c1, r2, c2)) {
    r1 = r2 = 0;
  }
  const int atRow = below ? (r2 + 1) : r1;
  pushTableUndo();
  ensureWorkingMetaAligned();
  const int prevRows = (int)g->grid.size();
  const int prevCols = tr::table_edit::gridCols(g->grid);
  if (tr::table_edit::insertRows(g->grid, g->spans, g->rawRowPx, atRow, 1)) {
    tr::table_edit::syncAlignsInsertRows(g->aligns, prevRows, prevCols, atRow, 1);
    tr::workspace::syncMetaInsertRows(g->cellMeta, prevRows, prevCols, atRow, 1);
    g->selRow = g->selEndRow = atRow;
    syncActiveTableFromWorkingGrid();
    markWorkspaceDirty();
    ensureCellVisible(g->selRow, std::max(0, g->selCol));
    setInfoBar(InfoSeverity::Success, L"已插入第 " + std::to_wstring(atRow + 1) + L" 行。");
    InvalidateRect(g->hwnd, nullptr, FALSE);
  }
}

void deleteSelectedRows() {
  if (!g || g->busy || g->grid.size() <= 1) return;
  int r1 = 0, c1 = 0, r2 = 0, c2 = 0;
  if (!getSelectionBounds(r1, c1, r2, c2)) return;
  if (r2 - r1 + 1 >= (int)g->grid.size()) {
    setInfoBar(InfoSeverity::Warning, L"至少保留 1 行数据。");
    return;
  }
  pushTableUndo();
  ensureWorkingMetaAligned();
  const auto spansBefore = g->spans;
  if (tr::table_edit::deleteRows(g->grid, g->spans, g->rawRowPx, r1, r2)) {
    tr::table_edit::syncAlignsDeleteRows(g->aligns, r1, r2);
    tr::workspace::syncMetaDeleteRows(g->cellMeta, spansBefore, r1, r2);
    int nr = std::min(r1, (int)g->grid.size() - 1);
    g->selRow = g->selEndRow = nr;
    syncActiveTableFromWorkingGrid();
    markWorkspaceDirty();
    setInfoBar(InfoSeverity::Success, L"已删除所选行。");
    InvalidateRect(g->hwnd, nullptr, FALSE);
  }
}

void insertColsAtSelection(bool right) {
  if (!g || g->busy || g->grid.empty()) return;
  int r1 = 0, c1 = 0, r2 = 0, c2 = 0;
  if (!getSelectionBounds(r1, c1, r2, c2)) {
    c1 = c2 = 0;
  }
  const int atCol = right ? (c2 + 1) : c1;
  pushTableUndo();
  ensureWorkingMetaAligned();
  const int prevRows = (int)g->grid.size();
  const int prevCols = tr::table_edit::gridCols(g->grid);
  if (tr::table_edit::insertCols(g->grid, g->spans, g->rawColPx, atCol, 1)) {
    tr::table_edit::syncAlignsInsertCols(g->aligns, prevRows, prevCols, atCol, 1);
    tr::workspace::syncMetaInsertCols(g->cellMeta, prevRows, prevCols, atCol, 1);
    g->selCol = g->selEndCol = atCol;
    syncActiveTableFromWorkingGrid();
    markWorkspaceDirty();
    ensureCellVisible(std::max(0, g->selRow), g->selCol);
    setInfoBar(InfoSeverity::Success, L"已插入第 " + excelColNameW(atCol) + L" 列。");
    InvalidateRect(g->hwnd, nullptr, FALSE);
  }
}

void deleteSelectedCols() {
  if (!g || g->busy || g->grid.empty() || g->colWidths.size() <= 1) return;
  int r1 = 0, c1 = 0, r2 = 0, c2 = 0;
  if (!getSelectionBounds(r1, c1, r2, c2)) return;
  if (c2 - c1 + 1 >= (int)g->colWidths.size()) {
    setInfoBar(InfoSeverity::Warning, L"至少保留 1 列数据。");
    return;
  }
  pushTableUndo();
  ensureWorkingMetaAligned();
  const auto spansBefore = g->spans;
  if (tr::table_edit::deleteCols(g->grid, g->spans, g->rawColPx, c1, c2)) {
    tr::table_edit::syncAlignsDeleteCols(g->aligns, c1, c2);
    tr::workspace::syncMetaDeleteCols(g->cellMeta, spansBefore, c1, c2);
    int nc = std::min(c1, std::max(0, tr::table_edit::gridCols(g->grid) - 1));
    g->selCol = g->selEndCol = nc;
    syncActiveTableFromWorkingGrid();
    markWorkspaceDirty();
    setInfoBar(InfoSeverity::Success, L"已删除所选列。");
    InvalidateRect(g->hwnd, nullptr, FALSE);
  }
}

void autoFitColumnWidth(int col) {
  if (!g || g->grid.empty() || col < 0 || col >= (int)g->colWidths.size()) return;
  pushTableUndo();
  float bestW = 52.0f;
  IDWriteTextFormat* fmt = g->fmtCellWrap ? g->fmtCellWrap : g->fmtBody;
  for (size_t r = 0; r < g->grid.size(); ++r) {
    if (col >= (int)g->grid[r].size()) continue;
    tr::CellSpan sp = gridSpanAt((int)r, col);
    if (sp.anchorRow >= 0 || sp.colspan > 1) continue;
    std::wstring w = utf8ToWide(g->grid[r][(size_t)col]);
    size_t start = 0;
    while (start <= w.size()) {
      size_t nl = w.find(L'\n', start);
      std::wstring line = (nl == std::wstring::npos) ? w.substr(start) : w.substr(start, nl - start);
      bestW = std::max(bestW, textWidth(line, fmt) + 20.0f);
      if (nl == std::wstring::npos) break;
      start = nl + 1;
    }
  }
  bestW = std::clamp(bestW, 44.0f, 520.0f);
  if (g->rawColPx.size() != g->colWidths.size()) g->rawColPx = g->colWidths;
  g->rawColPx[(size_t)col] = bestW;
  syncActiveTableFromWorkingGrid();
  InvalidateRect(g->hwnd, nullptr, FALSE);
}

void autoFitRowHeight(int row) {
  if (!g || row < 0 || row >= (int)g->grid.size()) return;
  pushTableUndo();
  if (g->rawRowPx.size() != g->grid.size()) g->rawRowPx = g->rowHeights;
  g->rawRowPx[(size_t)row] = kGridDefaultRowH;
  syncActiveTableFromWorkingGrid();
  InvalidateRect(g->hwnd, nullptr, FALSE);
}

void copyTableRow(int r) {
  if (!g || r < 0 || r >= (int)g->grid.size()) return;
  std::wstring line;
  const auto& row = g->grid[r];
  for (size_t c = 0; c < row.size(); ++c) {
    if (c > 0) line += L"\t";
    std::wstring cell = utf8ToWide(row[c]);
    for (wchar_t& ch : cell) {
      if (ch == L'\t' || ch == L'\r' || ch == L'\n') ch = L' ';
    }
    line += cell;
  }
  if (copyTextToClipboard(line)) {
    setInfoBar(InfoSeverity::Success, L"已复制第 " + std::to_wstring(r + 1) + L" 行，可直接粘贴到 Excel / WPS。");
  } else {
    setInfoBar(InfoSeverity::Error, L"复制失败：无法访问剪贴板。");
  }
}

void copyTableCol(int c) {
  if (!g || c < 0 || g->grid.empty()) return;
  std::wstring text;
  for (size_t r = 0; r < g->grid.size(); ++r) {
    if (r > 0) text += L"\r\n";
    if (c < (int)g->grid[r].size()) {
      std::wstring cell = utf8ToWide(g->grid[r][c]);
      for (wchar_t& ch : cell) {
        if (ch == L'\r' || ch == L'\n') ch = L' ';
      }
      text += cell;
    }
  }
  if (copyTextToClipboard(text)) {
    setInfoBar(InfoSeverity::Success, L"已复制第 " + excelColNameW(c) + L" 列，可直接粘贴到 Excel / WPS。");
  } else {
    setInfoBar(InfoSeverity::Error, L"复制失败：无法访问剪贴板。");
  }
}

void showTableCellContextMenu(int r, int c, POINT screenPt) {
  if (!g || !g->hwnd || g->busy || g->grid.empty()) return;
  HMENU menu = CreatePopupMenu();
  if (!menu) return;
  int r1 = r, c1 = c, r2 = r, c2 = c;
  getSelectionBounds(r1, c1, r2, c2);
  const std::wstring coord = excelColNameW(c) + std::to_wstring(r + 1);
  const bool canMerge = tr::table_edit::canMergeRange(g->grid, g->spans, r1, c1, r2, c2);
  const bool canUnmerge = tr::table_edit::hasMergeInRange(g->spans, r1, c1, r2, c2);
  const bool canDelRows = (r2 - r1 + 1) < (int)g->grid.size();
  const bool canDelCols = (c2 - c1 + 1) < (int)g->colWidths.size();

  AppendMenuW(menu, MF_STRING, kCellMenuEdit, (L"编辑单元格 " + coord + L"\tF2 / 双击").c_str());
  AppendMenuW(menu, MF_STRING, kCellMenuVerifyCell, L"标记为人工已核对\tCtrl+Shift+Space");
  const bool isForceTxt = (r >= 0 && r < (int)g->cellMeta.size() && c >= 0 &&
                           c < (int)g->cellMeta[(size_t)r].size() &&
                           g->cellMeta[(size_t)r][(size_t)c].userForceText);
  const bool isFlaggedMan = (r >= 0 && r < (int)g->cellMeta.size() && c >= 0 &&
                             c < (int)g->cellMeta[(size_t)r].size() &&
                             g->cellMeta[(size_t)r][(size_t)c].flaggedManual);
  AppendMenuW(menu, MF_STRING | (isForceTxt ? MF_CHECKED : 0), kCellMenuForceText,
              L"导出时强制保留为文本");
  AppendMenuW(menu, MF_STRING | (isFlaggedMan ? MF_CHECKED : 0), kCellMenuFlagReview,
              L"标记待确认");
  AppendMenuW(menu, MF_STRING, kCellMenuRevertCell, L"还原此单元格原文");
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(menu, MF_STRING, kCellMenuCopyCell, L"复制\tCtrl+C");
  AppendMenuW(menu, MF_STRING, kCellMenuCut, L"剪切\tCtrl+X");
  AppendMenuW(menu, MF_STRING, kCellMenuPaste, L"粘贴\tCtrl+V");
  AppendMenuW(menu, MF_STRING, kCellMenuClear, L"清空内容\tDelete");
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(menu, MF_STRING | (canMerge ? 0 : MF_GRAYED), kCellMenuMerge, L"合并单元格");
  AppendMenuW(menu, MF_STRING | (canUnmerge ? 0 : MF_GRAYED), kCellMenuUnmerge, L"取消合并");
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  const tr::CellAlign curAlign = tr::table_edit::alignAt(g->aligns, r, c);
  const tr::CellSpan curSp = gridSpanAt(r, c);
  const bool effCenter =
      (curAlign == tr::CellAlign::Center) ||
      (curAlign == tr::CellAlign::Default && (curSp.colspan > 1 || curSp.rowspan > 1));
  const bool effLeft =
      (curAlign == tr::CellAlign::Left) ||
      (curAlign == tr::CellAlign::Default && !(curSp.colspan > 1 || curSp.rowspan > 1));
  const bool effRight = (curAlign == tr::CellAlign::Right);
  AppendMenuW(menu, MF_STRING | (effCenter ? MF_CHECKED : 0), kCellMenuAlignCenter, L"居中对齐");
  AppendMenuW(menu, MF_STRING | (effLeft ? MF_CHECKED : 0), kCellMenuAlignLeft, L"左对齐");
  AppendMenuW(menu, MF_STRING | (effRight ? MF_CHECKED : 0), kCellMenuAlignRight, L"右对齐");
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(menu, MF_STRING, kCellMenuInsertRowAbove, L"在上方插入行");
  AppendMenuW(menu, MF_STRING, kCellMenuInsertRowBelow, L"在下方插入行");
  AppendMenuW(menu, MF_STRING | (canDelRows ? 0 : MF_GRAYED), kCellMenuDeleteRows, L"删除所选行");
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(menu, MF_STRING, kCellMenuInsertColLeft, L"在左侧插入列");
  AppendMenuW(menu, MF_STRING, kCellMenuInsertColRight, L"在右侧插入列");
  AppendMenuW(menu, MF_STRING | (canDelCols ? 0 : MF_GRAYED), kCellMenuDeleteCols, L"删除所选列");
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(menu, MF_STRING | (!g->tableUndoStack.empty() ? 0 : MF_GRAYED), kCellMenuUndo,
              L"撤销\tCtrl+Z");
  AppendMenuW(menu, MF_STRING | (!g->tableRedoStack.empty() ? 0 : MF_GRAYED), kCellMenuRedo,
              L"重做\tCtrl+Y");
  AppendMenuW(menu, MF_STRING | (canResetActiveTable() ? 0 : MF_GRAYED), kCellMenuResetTable,
              L"还原为初始识别结果");
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(menu, MF_STRING, kCellMenuCopyRow,
              (L"复制第 " + std::to_wstring(r + 1) + L" 行").c_str());
  AppendMenuW(menu, MF_STRING, kCellMenuCopyCol, (L"复制第 " + excelColNameW(c) + L" 列").c_str());
  AppendMenuW(menu, MF_STRING, kCellMenuCopyTable, L"复制整张表格");
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(menu, MF_STRING, kCellMenuExportXlsx, L"导出为 Excel (.xlsx)\tCtrl+S");
  AppendMenuW(menu, MF_STRING, kCellMenuExportExceptionCsv, L"导出匿名复核异常清单 (.csv)");
  applyWin32DarkMenuTheme(g->dark);
  SetForegroundWindow(g->hwnd);
  TrackPopupMenu(menu, TPM_RIGHTBUTTON, screenPt.x, screenPt.y, 0, g->hwnd, nullptr);
  DestroyMenu(menu);
}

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
    case kCtrlEditToggle:
      if (!g->busy && g->previewBmp) {
        if (g->layoutBarOpen) {
          g->layoutBarOpen = false;
          g->layoutDragging = false;
        }
        if (g->editBarOpen && g->editTool == AppState::EditTool::Crop) {
          applyCropMode();
        }
        g->editBarOpen = !g->editBarOpen;
        if (!g->editBarOpen) {
          g->editTool = AppState::EditTool::Pan;
          g->editingStroke = false;
          g->rightRestoringStroke = false;
          g->editingCrop = false;
          g->editSliderDragging = false;
          g->editCompareHolding = false;
          g->compareSplitDragging = false;
          g->previewHoverInImg = false;
          if (!g->imageCleanup.isActive()) {
            g->previewCleanupCache.clear();
            g->previewRawBgr.release();
            cancelPendingCleanupJobs(/*clearWorkerCache=*/true);
          }
        } else {
          requestAsyncPreviewCleanup(/*detectOnly=*/true);
          if (g->editTool == AppState::EditTool::Pan) {
            g->editTool = AppState::EditTool::SmartBrush;
          }
        }
        syncControlStates();
        layoutUI();
        if (g->previewFitMode) clampPreviewPan();
        InvalidateRect(g->hwnd, nullptr, FALSE);
      }
      break;
    case kCtrlLayoutToggle:
      if (!g->busy && !g->docxConverting && g->previewBmp) {
        if (g->editBarOpen) {
          if (g->editTool == AppState::EditTool::Crop) applyCropMode();
          g->editBarOpen = false;
          g->editTool = AppState::EditTool::Pan;
        }
        g->layoutBarOpen = !g->layoutBarOpen;
        g->layoutDragging = false;
        g->layoutDragMode = AppState::CropDragMode::None;
        syncControlStates();
        layoutUI();
        if (g->previewFitMode) clampPreviewPan();
        if (g->layoutBarOpen) {
          const int curPg = currentLayoutPageIndex();
          bool hasAnyOnPage = false;
          for (const auto& b : g->docLayoutBoxes) {
            if (b.pageIndex == curPg) { hasAnyOnPage = true; break; }
          }
          if (!hasAnyOnPage) startAutoDetectPageLayout();
        }
        InvalidateRect(g->hwnd, nullptr, FALSE);
      }
      break;
    case kCtrlLayoutAuto:
      startAutoDetectPageLayout();
      break;
    case kCtrlLayoutKindBase:
    case kCtrlLayoutKindBase + 1:
    case kCtrlLayoutKindBase + 2:
    case kCtrlLayoutKindBase + 3:
    case kCtrlLayoutKindBase + 4:
    case kCtrlLayoutKindBase + 5:
    case kCtrlLayoutKindBase + 6: {
      static const char* kKinds[kCtrlLayoutKindCount] = {
          "text", "title", "table", "formula", "chart", "image", "ignore",
      };
      const std::string chosen = kKinds[id - kCtrlLayoutKindBase];
      g->activeLayoutDrawKind = chosen;
      const int curPg = currentLayoutPageIndex();
      if (g->selectedLayoutBox >= 0 && g->selectedLayoutBox < (int)g->docLayoutBoxes.size() &&
          g->docLayoutBoxes[(size_t)g->selectedLayoutBox].pageIndex == curPg &&
          g->docLayoutBoxes[(size_t)g->selectedLayoutBox].kind != chosen) {
        pushLayoutUndo();
        g->docLayoutBoxes[(size_t)g->selectedLayoutBox].kind = chosen;
      }
      syncControlStates();
      InvalidateRect(g->hwnd, nullptr, FALSE);
      break;
    }
    case kCtrlLayoutDelete:
      deleteSelectedLayoutBox();
      break;
    case kCtrlLayoutUndo:
      undoLayoutEdit();
      break;
    case kCtrlLayoutClear: {
      const int curPg = currentLayoutPageIndex();
      bool anyOnPage = false;
      for (const auto& b : g->docLayoutBoxes) {
        if (b.pageIndex == curPg) { anyOnPage = true; break; }
      }
      if (anyOnPage) {
        pushLayoutUndo();
        g->docLayoutBoxes.erase(
            std::remove_if(g->docLayoutBoxes.begin(), g->docLayoutBoxes.end(),
                           [curPg](const tr::DocLayoutBox& b) { return b.pageIndex == curPg; }),
            g->docLayoutBoxes.end());
        g->selectedLayoutBox = -1;
        syncControlStates();
        InvalidateRect(g->hwnd, nullptr, FALSE);
      }
      break;
    }
    case kCtrlLayoutExport:
      startConvertToDocxDialog();
      break;
    case kCtrlEditModeSmart:
      if (g->editTool == AppState::EditTool::Crop) applyCropMode();
      g->editTool = AppState::EditTool::SmartBrush;
      g->editCompareHolding = false;
      syncControlStates();
      layoutUI();
      InvalidateRect(g->hwnd, nullptr, FALSE);
      break;
    case kCtrlEditModePickWm:
      if (g->editTool == AppState::EditTool::Crop) applyCropMode();
      g->editTool = AppState::EditTool::PickWatermark;
      g->editCompareHolding = false;
      syncControlStates();
      layoutUI();
      InvalidateRect(g->hwnd, nullptr, FALSE);
      break;
    case kCtrlEditModeErase:
      if (g->editTool == AppState::EditTool::Crop) applyCropMode();
      g->editTool = AppState::EditTool::EraseBrush;
      g->editCompareHolding = false;
      syncControlStates();
      layoutUI();
      InvalidateRect(g->hwnd, nullptr, FALSE);
      break;
    case kCtrlEditModeCrop:
      if (g->editTool != AppState::EditTool::Crop) enterCropMode();
      break;
    case kCtrlEditCropApply:
      applyCropMode();
      break;
    case kCtrlEditCropCancel:
      cancelCropMode();
      break;
    case kCtrlEditAutoRed:
      pushEditUndo();
      g->imageCleanup.autoRedStamp = !g->imageCleanup.autoRedStamp;
      g->editCompareHolding = false;
      g->smartBannerKind = AppState::SmartBannerKind::None;
      rebuildEditedPreviewBitmap();
      syncControlStates();
      layoutUI();
      InvalidateRect(g->hwnd, nullptr, FALSE);
      break;
    case kCtrlEditAutoWm:
      pushEditUndo();
      g->imageCleanup.autoWatermark = !g->imageCleanup.autoWatermark;
      g->imageCleanup.userExplicitWatermark = g->imageCleanup.autoWatermark;
      g->editCompareHolding = false;
      g->smartBannerKind = AppState::SmartBannerKind::None;
      rebuildEditedPreviewBitmap();
      syncControlStates();
      layoutUI();
      InvalidateRect(g->hwnd, nullptr, FALSE);
      break;
    case kCtrlEditRotate:
      g->imageCleanup.rotateQuarter = (g->imageCleanup.rotateQuarter + 1) % 4;
      g->imageCleanup.hasCrop = true;
      g->imageCleanup.cropX0 = 0.04f;
      g->imageCleanup.cropY0 = 0.04f;
      g->imageCleanup.cropX1 = 0.96f;
      g->imageCleanup.cropY1 = 0.96f;
      g->editCompareHolding = false;
      g->previewCleanupCache.clear();
      rebuildEditedPreviewBitmap(/*resetViewAfter=*/true);
      syncControlStates();
      layoutUI();
      resetPreviewViewForCurrentImage();
      InvalidateRect(g->hwnd, nullptr, FALSE);
      break;
    case kCtrlEditUndo:
      undoImageEdit();
      break;
    case kCtrlEditReset:
      if (g->imageCleanup.isActive() || g->imageCleanup.hasScopeStrokes() ||
          g->imageCleanup.hasProtectStrokes()) {
        pushEditUndo();
        g->imageCleanup = tr::ImageCleanupConfig{};
        g->editCompareHolding = false;
        g->compareSplitMode = false;
        g->smartBannerKind = AppState::SmartBannerKind::None;
        g->previewCleanupCache.clear();
        cancelPendingCleanupJobs();
        release(g->previewEditedBmp);
        release(g->previewOrigWorkBmp);
        g->origWorkBmpKey = 0;
        if (g->editTool == AppState::EditTool::Crop) g->editTool = AppState::EditTool::SmartBrush;
        syncControlStates();
        layoutUI();
        InvalidateRect(g->hwnd, nullptr, FALSE);
      }
      break;
    case kCtrlEditPdfAll:
      g->imageCleanup.applyToAllPdfPages = !g->imageCleanup.applyToAllPdfPages;
      syncControlStates();
      InvalidateRect(g->hwnd, nullptr, FALSE);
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
      {
        auto comboDirUtf8 = [](int id) -> std::string {
          const Ctrl* c = findCtrl(id);
          if (!c || c->sel < 0 || c->sel >= c->itemCount) return {};
          return wideToUtf8(c->items[c->sel].dir);
        };
        g->ocrSource = comboDirUtf8(kCtrlComboSource);
        g->structureModel = comboDirUtf8(kCtrlComboStruct);
        g->detModel = comboDirUtf8(kCtrlComboDet);
        g->recModel = comboDirUtf8(kCtrlComboRec);
      }
      saveHotkeySettings();
      syncControlStates();
      layoutUI();
      setInfoBar(InfoSeverity::Info, L"已恢复为推荐模型组合。");
      break;
    case kCtrlRunOrCancel:
      if (g->busy) cancelRecognition();
      else startRecognition();
      break;
    case kCtrlResultRunNow:
      if (!g->busy && !g->imagePath.empty()) startRecognition();
      break;
    case kCtrlSidebarToggle:
      g->sidebarCollapsed = !g->sidebarCollapsed;
      g->openCombo = -1;
      saveHotkeySettings();
      syncControlStates();
      layoutUI();
      break;
    case kCtrlAdvancedToggle:
      g->advancedExpanded = !g->advancedExpanded;
      g->openCombo = -1;
      g->sidebarScrollY = 0.0f;
      saveHotkeySettings();
      syncControlStates();
      layoutUI();
      break;
    case kCtrlToggleAutoEnhance:
      toggleAutoPreprocess();
      break;
    case kCtrlToggleAutoRec:
      toggleAutoRecognize();
      break;
    case kCtrlExportXlsx:
      exportXlsxDialog();
      break;
    case kCtrlConvertDocx:
      startConvertToDocxDialog();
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
      if (!g->previewFitMode && std::fabs(currentPreviewScale(cv) - 1.0f) < 0.02f) {
        resetPreviewViewForCurrentImage();
      } else {
        const D2D1_RECT_F st = previewStageRect(cv);
        zoomPreviewAt(1.0f, (st.left + st.right) * 0.5f, (st.top + st.bottom) * 0.5f);
      }
      break;
    }
    case kCtrlZoomFit:
      resetPreviewViewForCurrentImage();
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
      if (!g->tableFitMode && std::fabs(currentTableScale(body) - 1.0f) < 0.02f) {
        onCommand(kCtrlTableZoomFit);
      } else {
        const float cx = (body.left + kGridGutterW + body.right - kGridSbSize) * 0.5f;
        const float cy = (body.top + kGridColHeaderH + body.bottom - kGridSbSize) * 0.5f;
        zoomTableAt(1.0f, cx, cy);
      }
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
    case kCtrlTableUndo:
      undoTableEdit();
      break;
    case kCtrlTableRedo:
      redoTableEdit();
      break;
    case kCtrlTableReset:
      resetActiveTableEdits();
      break;
    case kCtrlTableNextSuspicious:
      jumpToNextSuspiciousCell(false);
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
      saveHotkeySettings();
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
  if (c.id == kCtrlComboQuickMode) {
    const std::wstring dir = c.items[item].dir;
    if (dir == L"cloud-baidu" || dir == L"cloud-tencent") {
      const bool wantTencent = (dir == L"cloud-tencent");
      if (Ctrl* src = findCtrl(kCtrlComboSource); src && src->itemCount > 1) {
        const std::wstring curSrc = src->items[src->sel].dir;
        const bool alreadyMatch = wantTencent ? (curSrc.rfind(L"tencent-", 0) == 0)
                                              : (curSrc != L"local" && curSrc.rfind(L"tencent-", 0) != 0);
        if (!alreadyMatch) {
          int pick = -1;
          for (int i = 0; i < src->itemCount; ++i) {
            const std::wstring d = src->items[i].dir;
            if (wantTencent && d == L"tencent-v3") { pick = i; break; }
            if (!wantTencent && d == L"PP-OCRv6") { pick = i; break; }
          }
          if (pick < 0) {
            for (int i = 0; i < src->itemCount; ++i) {
              const std::wstring d = src->items[i].dir;
              if (wantTencent ? (d.rfind(L"tencent-", 0) == 0)
                              : (d != L"local" && d.rfind(L"tencent-", 0) != 0)) {
                pick = i;
                break;
              }
            }
          }
          if (pick >= 0) src->sel = pick;
        }
      }
      if (!wantTencent && algorithmUsesVlm()) {
        g->tableAlgorithm = tr::TableAlgorithm::Auto;
        if (Ctrl* alg = findCtrl(kCtrlComboAlgorithm)) {
          for (int i = 0; i < alg->itemCount; ++i) {
            if (alg->items[i].dir == L"auto") { alg->sel = i; break; }
          }
        }
      }
      g->advancedExpanded = true;
      if (const Ctrl* src = findCtrl(kCtrlComboSource); src && src->sel >= 0 && src->sel < src->itemCount) {
        g->ocrSource = wideToUtf8(src->items[src->sel].dir);
      }
      saveHotkeySettings();
      syncControlStates();
      layoutUI();
      setInfoBar(InfoSeverity::Info,
                 wantTencent ? L"已切换至腾讯云表格识别，请在下方填写 SecretId / SecretKey。"
                             : L"已切换至百度云端 PP-OCR，请在下方填写云端 Token。");
      InvalidateRect(g->hwnd, nullptr, FALSE);
      return;
    }
    if (Ctrl* src = findCtrl(kCtrlComboSource)) {
      for (int i = 0; i < src->itemCount; ++i) {
        if (src->items[i].dir == L"local") {
          src->sel = i;
          break;
        }
      }
    }
    if (Ctrl* alg = findCtrl(kCtrlComboAlgorithm)) {
      for (int i = 0; i < alg->itemCount; ++i) {
        if (alg->items[i].dir == dir) {
          alg->sel = i;
          break;
        }
      }
    }
    g->tableAlgorithm = dirToAlgorithm(dir);
    if (const Ctrl* src = findCtrl(kCtrlComboSource); src && src->sel >= 0 && src->sel < src->itemCount) {
      g->ocrSource = wideToUtf8(src->items[src->sel].dir);
    }
    saveHotkeySettings();
    syncControlStates();
    layoutUI();
    setInfoBar(InfoSeverity::Info, L"已切换为「" + std::wstring(c.items[item].label) + L"」：" +
                                       quickModeHintText(item));
    InvalidateRect(g->hwnd, nullptr, FALSE);
    return;
  }
  if (c.id == kCtrlComboSource) {
    const std::wstring dir = c.items[item].dir;
    g->ocrSource = wideToUtf8(dir);
    saveHotkeySettings();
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
    if (g->tableAlgorithm == tr::TableAlgorithm::Auto) {
      setInfoBar(InfoSeverity::Info,
                 L"已切换至自动选择（推荐）：电子 PDF 直提，常规表用内置引擎，疑难表自动切换 MinerU / 本地 VLM。");
    } else if (g->tableAlgorithm == tr::TableAlgorithm::MinerU) {
      setInfoBar(InfoSeverity::Info,
                 L"已切换至 MinerU v4.4.1 Basic 算法（PP-OCR + SLANet_plus / 有线表重建），同时支持图片与 PDF。");
    } else if (g->tableAlgorithm == tr::TableAlgorithm::MinerUStandard) {
      setInfoBar(InfoSeverity::Info,
                 L"已切换至 MinerU2.5-Pro Standard（电子 PDF 优先提取原生文本层表格，图片/扫描件走 VLM，支持 CPU/GPU）。");
    } else if (g->tableAlgorithm == tr::TableAlgorithm::MinerUAdvanced) {
      setInfoBar(InfoSeverity::Info,
                 L"已切换至 MinerU2.5-Pro Advanced（图片与 PDF 全部走 VLM 端到端识别，支持 CPU/GPU）。");
    } else {
      setInfoBar(InfoSeverity::Info, L"已切换至内置引擎（PP-OCR + 单元格检测 + 网格重建）。");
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
      setInfoBar(InfoSeverity::Info,
                 L"PP-OCR / 表格模型推理设备已切换为 GPU 加速模式（CUDA / DirectML / OpenVINO）。");
    } else {
      setInfoBar(InfoSeverity::Info,
                 L"PP-OCR / 表格模型推理设备已切换为自动模式（自动协同 GPU / CPU，不可用时回退 CPU）。");
    }
    InvalidateRect(g->hwnd, nullptr, FALSE);
  }
  if (c.id == kCtrlComboPreprocessMode) {
    const std::wstring& dir = c.items[item].dir;
    const bool keepOrient = g->enhance.autoOrient;
    if (dir == L"scan") {
      g->enhance = tr::EnhanceOptions::forPreset(tr::PreprocessMode::ScanPhoto, keepOrient);
      g->enhance.mode = tr::PreprocessMode::Manual;
      setInfoBar(
          InfoSeverity::Info,
          L"已套用模板「扫描 / 拍照」（去留白 + 透视矫正 + 轻微纠偏 + 阴影匀光 + 去噪/褪色/锐化 + 二次精识），可直接微调。");
    } else if (dir == L"interference") {
      g->enhance = tr::EnhanceOptions::forPreset(tr::PreprocessMode::Interference, keepOrient);
      g->enhance.mode = tr::PreprocessMode::Manual;
      setInfoBar(InfoSeverity::Info,
                 L"已套用模板「水印 / 红章」（去留白 + 去水印 + 去红章 + 二次精识），可直接点下方选项微调。");
    } else if (dir == L"dark") {
      g->enhance = tr::EnhanceOptions::forPreset(tr::PreprocessMode::DarkColor, keepOrient);
      g->enhance.mode = tr::PreprocessMode::Manual;
      setInfoBar(InfoSeverity::Info,
                 L"已套用模板「深色 / 彩底」（去留白 + 深色反色 + 彩色格线 + 二次精识），可直接点下方选项微调。");
    } else if (dir == L"low_quality") {
      g->enhance = tr::EnhanceOptions::forPreset(tr::PreprocessMode::LowQuality, keepOrient);
      g->enhance.mode = tr::PreprocessMode::Manual;
      setInfoBar(
          InfoSeverity::Info,
          L"已套用模板「低质 / 模糊」（去留白 + 轻微纠偏 + 阴影匀光 + 去噪点 + 褪色增强 + 模糊锐化 + 二次精识），可直接微调。");
    } else if (dir == L"all") {
      g->enhance = tr::EnhanceOptions::allEnabled();
      g->enhance.autoOrient = keepOrient;
      setInfoBar(InfoSeverity::Info, L"已勾选全部 14 项图像增强开关，可直接点下方选项微调。");
    } else if (dir == L"none") {
      g->enhance = tr::EnhanceOptions{};
      g->enhance.autoOrient = keepOrient;
      setInfoBar(InfoSeverity::Info, L"已关闭全部图像增强开关（按原图默认识别）。");
    }
    saveHotkeySettings();
    syncControlStates();
    InvalidateRect(g->hwnd, nullptr, FALSE);
  }
  if (c.id == kCtrlComboStruct) {
    g->structureModel = wideToUtf8(c.items[item].dir);
    saveHotkeySettings();
  }
  if (c.id == kCtrlComboDet) {
    g->detModel = wideToUtf8(c.items[item].dir);
    saveHotkeySettings();
  }
  if (c.id == kCtrlComboRec) {
    g->recModel = wideToUtf8(c.items[item].dir);
    saveHotkeySettings();
  }
  if (c.id == kCtrlComboDet && c.items[item].dir == L"PP-OCRv6_small_det") {
    setInfoBar(InfoSeverity::Warning, L"提示：PP-OCRv6_small_det 对小字号文本可能漏检，建议使用 medium_det。");
  }
}

// ---------------------------------------------------------------------------
// Window Procedure
// ---------------------------------------------------------------------------
LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
  if (g && g->taskbarCreatedMsg != 0 && msg == g->taskbarCreatedMsg) {
    g->lastTaskbarPct = -2;
    g->lastTaskbarPhase = ProgressPhase::None;
    updateTaskbarAndTitleProgress();
    return 0;
  }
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
      g->taskbarCreatedMsg = RegisterWindowMessageW(L"TaskbarButtonCreated");
      if (SUCCEEDED(CoCreateInstance(CLSID_TaskbarList, nullptr, CLSCTX_INPROC_SERVER,
                                     IID_PPV_ARGS(&g->taskbarList)))) {
        g->taskbarList->HrInit();
      }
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
        case NIN_BALLOONUSERCLICK:
          showMainWindow();
          if (g->lastBalloonAction == BalloonClickAction::OpenUpdate) {
            if (g->updateDownloading) {
              g->updatePhase = UpdateDialogPhase::Downloading;
              openUpdateDialog(true);
            } else if (!g->stagedUpdateVersion.empty()) {
              g->updatePhase = UpdateDialogPhase::Ready;
              openUpdateDialog(true);
            } else if (!g->availableUpdate.version.empty()) {
              g->updatePhase = UpdateDialogPhase::Available;
              openUpdateDialog(true);
            }
          }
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
        case kTrayMenuBgPopup:
          setBackgroundAction(kBgActionPopup);
          return 0;
        case kTrayMenuAutoCopyTsv:
          setBackgroundAction(kBgActionCopyTsv);
          return 0;
        case kTrayMenuBgWps:
          setBackgroundAction(kBgActionSendToWps);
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
        case kCellMenuEdit:
          if (g->selRow >= 0 && g->selCol >= 0) editTableCell(g->selRow, g->selCol);
          return 0;
        case kCellMenuCopyCell:
          copySelectionToClipboard();
          return 0;
        case kCellMenuCut:
          cutSelectionToClipboard();
          return 0;
        case kCellMenuPaste:
          pasteClipboardToGrid();
          return 0;
        case kCellMenuClear:
          clearSelectedCells();
          return 0;
        case kCellMenuMerge:
          mergeSelectedCells();
          return 0;
        case kCellMenuUnmerge:
          unmergeSelectedCells();
          return 0;
        case kCellMenuAlignCenter:
          alignSelectedCells(tr::CellAlign::Center);
          return 0;
        case kCellMenuAlignLeft:
          alignSelectedCells(tr::CellAlign::Left);
          return 0;
        case kCellMenuAlignRight:
          alignSelectedCells(tr::CellAlign::Right);
          return 0;
        case kCellMenuInsertRowAbove:
          insertRowsAtSelection(false);
          return 0;
        case kCellMenuInsertRowBelow:
          insertRowsAtSelection(true);
          return 0;
        case kCellMenuDeleteRows:
          deleteSelectedRows();
          return 0;
        case kCellMenuInsertColLeft:
          insertColsAtSelection(false);
          return 0;
        case kCellMenuInsertColRight:
          insertColsAtSelection(true);
          return 0;
        case kCellMenuDeleteCols:
          deleteSelectedCols();
          return 0;
        case kCellMenuUndo:
          undoTableEdit();
          return 0;
        case kCellMenuRedo:
          redoTableEdit();
          return 0;
        case kCellMenuResetTable:
          resetActiveTableEdits();
          return 0;
        case kCellMenuCopyRow:
          if (g->selRow >= 0) copyTableRow(g->selRow);
          return 0;
        case kCellMenuCopyCol:
          if (g->selCol >= 0) copyTableCol(g->selCol);
          return 0;
        case kCellMenuCopyTable:
          copyTableAsTsv();
          return 0;
        case kCellMenuExportXlsx:
          exportXlsxDialog();
          return 0;
        case kCellMenuVerifyCell:
          verifySelectedCells();
          return 0;
        case kCellMenuForceText:
          toggleForceTextSelectedCells();
          return 0;
        case kCellMenuFlagReview:
          toggleManualFlagSelectedCells();
          return 0;
        case kCellMenuRevertCell:
          revertSelectedCellToOriginal();
          return 0;
        case kCellMenuExportExceptionCsv:
          exportAnonymizedExceptionCsvDialog();
          return 0;
      }
      break;

    case WM_GETMINMAXINFO: {
      auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
      float scale = g ? (g->dpi / 96.0f) : 1.0f;
      mmi->ptMinTrackSize.x = (LONG)(840.0f * scale);
      mmi->ptMinTrackSize.y = (LONG)(600.0f * scale);
      return 0;
    }

    case WM_ACTIVATE:
      g->windowActive = (LOWORD(wParam) != WA_INACTIVE);
      if (g->windowActive) clearTaskbarErrorState();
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
      if ((wParam == SIZE_MAXIMIZED || wParam == SIZE_RESTORED) && IsWindowVisible(hwnd) &&
          captureWindowPlacement()) {
        saveHotkeySettings();
      }
      return 0;
    }

    case WM_EXITSIZEMOVE:
      if (captureWindowPlacement()) saveHotkeySettings();
      return 0;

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

      if (g->closeDialogOpen || g->updateDialogOpen || g->offlineDialogOpen || g->settingsOpen ||
          g->inputModal.open)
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

      for (int id : {kCtrlAbout, kCtrlCheckUpdate, kCtrlSettings, kCtrlSidebarToggle,
                     kCtrlPinToggle, kCtrlThemeToggle}) {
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
      if (wParam == kDraftAutoSaveTimerId) {
        KillTimer(hwnd, kDraftAutoSaveTimerId);
        saveDraftSnapshotIfAllowed();
        return 0;
      }
      if (wParam == kModelIdleTimerId) {
        // The worker has been joined by the time busy is false, so no run is using the
        // cached recognizer. Free its predictors and let the next run reload them.
        KillTimer(hwnd, kModelIdleTimerId);
        if (!g->busy) {
          {
            std::lock_guard<std::mutex> lock(g->recMutex);
            if (g->cachedRec) g->cachedRec->releaseModels();
          }
          trimProcessMemory();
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
      if (g->offlineDialogOpen) {
        int h = hitOfflineDialogElement(dp.x, dp.y);
        if (h != g->offlineDialogHot) {
          g->offlineDialogHot = h;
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
        if (std::abs(pt.x - g->panStartPt.x) > 4 || std::abs(pt.y - g->panStartPt.y) > 4) {
          g->middlePanDragged = true;
        }
        float scale = g->dpi / 96.0f;
        g->previewPanX = g->panStartX + (pt.x - g->panStartPt.x) / scale;
        g->previewPanY = g->panStartY + (pt.y - g->panStartPt.y) / scale;
        clampPreviewPan();
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }

      if (g->previewVThumbDown) {
        const D2D1_RECT_F stage = previewStageRect(g->layout.previewCanvas);
        const float stageH = std::max(1.0f, stage.bottom - stage.top);
        const D2D1_RECT_F dst = previewImageDestRect();
        const float dh = dst.bottom - dst.top;
        if (dh > stageH + 4.0f) {
          const float trackTop = stage.top + 8.0f;
          const float trackBot = stage.bottom - 8.0f;
          const float trackH = std::max(24.0f, trackBot - trackTop);
          const float thumbH = std::clamp(trackH * (stageH / dh), 32.0f, trackH);
          const float travel = std::max(1.0f, trackH - thumbH);
          const float maxPanY = (dh - stageH) * 0.5f + 14.0f;
          const float t = std::clamp((dp.y - g->previewVThumbDragOff - trackTop) / travel, 0.0f, 1.0f);
          g->previewPanY = maxPanY - t * (2.0f * maxPanY);
          clampPreviewPan();
          InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
      }

      if (g->editSliderDragging) {
        applyEditSliderAtX(dp.x);
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }

      if (g->compareSplitDragging) {
        const D2D1_RECT_F dst = previewImageDestRect();
        const float dw = std::max(1.0f, dst.right - dst.left);
        g->compareSplitX = std::clamp((dp.x - dst.left) / dw, 0.05f, 0.95f);
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }

      if (g->editingStroke && !g->imageCleanup.strokes.empty()) {
        float nx = 0.0f, ny = 0.0f;
        if (dipToPreviewNorm(dp, &nx, &ny, /*clampToImage=*/true)) {
          auto& pts = g->imageCleanup.strokes.back().pts;
          if (pts.empty() || std::hypot(nx - pts.back().x, ny - pts.back().y) >= 0.002f) {
            pts.emplace_back(nx, ny);
          }
          g->previewHoverDip = dp;
          g->previewHoverInImg = true;
          InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
      }

      if (g->layoutDragging && g->selectedLayoutBox >= 0 &&
          g->selectedLayoutBox < (int)g->docLayoutBoxes.size()) {
        float nx = 0.0f, ny = 0.0f;
        if (dipToPreviewNorm(dp, &nx, &ny, /*clampToImage=*/true)) {
          constexpr double kMinSpan = 0.015;
          const double dx = (double)nx - (double)g->layoutStartNorm.x;
          const double dy = (double)ny - (double)g->layoutStartNorm.y;
          auto& b = g->docLayoutBoxes[(size_t)g->selectedLayoutBox];
          const auto& orig = g->layoutOrigBox;
          switch (g->layoutDragMode) {
            case AppState::CropDragMode::NewBox:
              b.x0 = std::min((double)g->layoutStartNorm.x, (double)nx);
              b.y0 = std::min((double)g->layoutStartNorm.y, (double)ny);
              b.x1 = std::max((double)g->layoutStartNorm.x, (double)nx);
              b.y1 = std::max((double)g->layoutStartNorm.y, (double)ny);
              break;
            case AppState::CropDragMode::Move: {
              const double w = (double)(orig.right - orig.left);
              const double h = (double)(orig.bottom - orig.top);
              b.x0 = std::clamp((double)orig.left + dx, 0.0, 1.0 - w);
              b.y0 = std::clamp((double)orig.top + dy, 0.0, 1.0 - h);
              b.x1 = b.x0 + w;
              b.y1 = b.y0 + h;
              break;
            }
            case AppState::CropDragMode::TL:
              b.x0 = std::clamp((double)nx, 0.0, (double)orig.right - kMinSpan);
              b.y0 = std::clamp((double)ny, 0.0, (double)orig.bottom - kMinSpan);
              break;
            case AppState::CropDragMode::TR:
              b.x1 = std::clamp((double)nx, (double)orig.left + kMinSpan, 1.0);
              b.y0 = std::clamp((double)ny, 0.0, (double)orig.bottom - kMinSpan);
              break;
            case AppState::CropDragMode::BL:
              b.x0 = std::clamp((double)nx, 0.0, (double)orig.right - kMinSpan);
              b.y1 = std::clamp((double)ny, (double)orig.top + kMinSpan, 1.0);
              break;
            case AppState::CropDragMode::BR:
              b.x1 = std::clamp((double)nx, (double)orig.left + kMinSpan, 1.0);
              b.y1 = std::clamp((double)ny, (double)orig.top + kMinSpan, 1.0);
              break;
            case AppState::CropDragMode::Left:
              b.x0 = std::clamp((double)nx, 0.0, (double)orig.right - kMinSpan);
              break;
            case AppState::CropDragMode::Right:
              b.x1 = std::clamp((double)nx, (double)orig.left + kMinSpan, 1.0);
              break;
            case AppState::CropDragMode::Top:
              b.y0 = std::clamp((double)ny, 0.0, (double)orig.bottom - kMinSpan);
              break;
            case AppState::CropDragMode::Bottom:
              b.y1 = std::clamp((double)ny, (double)orig.top + kMinSpan, 1.0);
              break;
            default:
              break;
          }
          InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
      }

      if (g->editingCrop) {
        float nx = 0.0f, ny = 0.0f;
        if (dipToPreviewNorm(dp, &nx, &ny, /*clampToImage=*/true)) {
          constexpr float kMinSpan = 0.025f;
          const float dx = nx - g->cropStartNorm.x;
          const float dy = ny - g->cropStartNorm.y;
          auto& c = g->imageCleanup;
          const auto& orig = g->cropOrigBox;
          switch (g->cropDragMode) {
            case AppState::CropDragMode::NewBox:
              c.cropX0 = std::min(g->cropStartNorm.x, nx);
              c.cropY0 = std::min(g->cropStartNorm.y, ny);
              c.cropX1 = std::max(g->cropStartNorm.x, nx);
              c.cropY1 = std::max(g->cropStartNorm.y, ny);
              break;
            case AppState::CropDragMode::Move: {
              const float w = orig.right - orig.left;
              const float h = orig.bottom - orig.top;
              c.cropX0 = std::clamp(orig.left + dx, 0.0f, 1.0f - w);
              c.cropY0 = std::clamp(orig.top + dy, 0.0f, 1.0f - h);
              c.cropX1 = c.cropX0 + w;
              c.cropY1 = c.cropY0 + h;
              break;
            }
            case AppState::CropDragMode::TL:
              c.cropX0 = std::clamp(nx, 0.0f, orig.right - kMinSpan);
              c.cropY0 = std::clamp(ny, 0.0f, orig.bottom - kMinSpan);
              break;
            case AppState::CropDragMode::TR:
              c.cropX1 = std::clamp(nx, orig.left + kMinSpan, 1.0f);
              c.cropY0 = std::clamp(ny, 0.0f, orig.bottom - kMinSpan);
              break;
            case AppState::CropDragMode::BL:
              c.cropX0 = std::clamp(nx, 0.0f, orig.right - kMinSpan);
              c.cropY1 = std::clamp(ny, orig.top + kMinSpan, 1.0f);
              break;
            case AppState::CropDragMode::BR:
              c.cropX1 = std::clamp(nx, orig.left + kMinSpan, 1.0f);
              c.cropY1 = std::clamp(ny, orig.top + kMinSpan, 1.0f);
              break;
            case AppState::CropDragMode::Left:
              c.cropX0 = std::clamp(nx, 0.0f, orig.right - kMinSpan);
              break;
            case AppState::CropDragMode::Right:
              c.cropX1 = std::clamp(nx, orig.left + kMinSpan, 1.0f);
              break;
            case AppState::CropDragMode::Top:
              c.cropY0 = std::clamp(ny, 0.0f, orig.bottom - kMinSpan);
              break;
            case AppState::CropDragMode::Bottom:
              c.cropY1 = std::clamp(ny, orig.top + kMinSpan, 1.0f);
              break;
            default:
              break;
          }
          InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
      }

      if (g->previewBmp) {
        const bool cpHot = ptInRect(g->layout.previewComparePill, dp.x, dp.y);
        if (cpHot != g->comparePillHot) {
          g->comparePillHot = cpHot;
          dirty = true;
        }
        const bool saHot = ptInRect(g->layout.previewSmartApplyBtn, dp.x, dp.y);
        const bool scHot = ptInRect(g->layout.previewSmartCloseBtn, dp.x, dp.y);
        if (saHot != g->smartBannerApplyHot || scHot != g->smartBannerCloseHot) {
          g->smartBannerApplyHot = saHot;
          g->smartBannerCloseHot = scHot;
          dirty = true;
        }
        if (g->editBarOpen) {
          const bool sHot = ptInRect(g->layout.previewEditSlider, dp.x, dp.y);
          if (sHot != g->editSliderHot) {
            g->editSliderHot = sHot;
            dirty = true;
          }
          const bool inCanvas = ptInRect(g->layout.previewCanvas, dp.x, dp.y) &&
                                !ptInRect(g->layout.previewZoomDock, dp.x, dp.y) &&
                                !ptInRect(g->layout.previewPageDock, dp.x, dp.y) &&
                                !ptInRect(g->layout.previewComparePill, dp.x, dp.y) &&
                                !ptInRect(g->layout.previewSmartBanner, dp.x, dp.y);
          if (isEditBrushTool()) {
            const bool inImg = inCanvas && dipToPreviewNorm(dp, nullptr, nullptr, false);
            if (inImg || g->previewHoverInImg) {
              g->previewHoverDip = dp;
              g->previewHoverInImg = inImg;
              dirty = true;
            }
          } else if (g->previewHoverInImg) {
            g->previewHoverInImg = false;
            dirty = true;
          }
        }
      }

      if (g->sidebarThumbDown && g->sidebarMaxScrollY > 0.5f) {
        const D2D1_RECT_F& vp = g->layout.modelCardViewport;
        const float trackTop = vp.top + 4.0f;
        const float trackH = std::max(1.0f, (vp.bottom - 4.0f) - trackTop);
        const float thumbH = g->sidebarThumbRect.bottom - g->sidebarThumbRect.top;
        float frac = (trackH > thumbH)
                         ? ((dp.y - g->thumbDragOffset - trackTop) / (trackH - thumbH))
                         : 0.0f;
        g->sidebarScrollY = std::clamp(frac * g->sidebarMaxScrollY, 0.0f, g->sidebarMaxScrollY);
        layoutUI();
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

      if (g->cellEditing && g->editDraggingText) {
        int pos = g->cellEditInFormulaBar ? computeFormulaBarCaretAtX(dp.x)
                                          : computeInlineEditorCaretAtPoint(dp);
        if (pos != g->editCaret) {
          g->editCaret = pos;
          g->caretPhase = true;
          InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
      }

      if (g->gridDrag != AppState::GridDragMode::None) {
        const D2D1_RECT_F& body = g->layout.tableBody;
        if (g->gridDrag == AppState::GridDragMode::ResizeCol &&
            g->resizeIndex >= 0 && g->resizeIndex < (int)g->colWidths.size()) {
          if (!g->resizePushedUndo) {
            pushTableUndo();
            g->resizePushedUndo = true;
          }
          TableMetrics tm = computeTableMetrics(body);
          const float baseScale = computeTableBaseColScale(tm.viewW) * tm.zoom;
          const float delta = (baseScale > 1e-4f) ? ((dp.x - g->resizeStartDip) / baseScale) : 0.0f;
          float newW = std::clamp(g->resizeStartSize + delta, 36.0f, 640.0f);
          if (g->rawColPx.size() != g->colWidths.size()) g->rawColPx = g->colWidths;
          g->rawColPx[(size_t)g->resizeIndex] = newW;
          syncActiveTableFromWorkingGrid();
          InvalidateRect(hwnd, nullptr, FALSE);
          return 0;
        }
        if (g->gridDrag == AppState::GridDragMode::ResizeRow &&
            g->resizeIndex >= 0 && g->resizeIndex < (int)g->grid.size()) {
          if (!g->resizePushedUndo) {
            pushTableUndo();
            g->resizePushedUndo = true;
          }
          TableMetrics tm = computeTableMetrics(body);
          const float baseRowScale = std::clamp(computeTableBaseColScale(tm.viewW), 0.85f, 1.25f) * tm.zoom;
          const float delta = (baseRowScale > 1e-4f) ? ((dp.y - g->resizeStartDip) / baseRowScale) : 0.0f;
          float newH = std::clamp(g->resizeStartSize + delta, 22.0f, 360.0f);
          if (g->rawRowPx.size() != g->grid.size()) g->rawRowPx = g->rowHeights;
          g->rawRowPx[(size_t)g->resizeIndex] = newH;
          syncActiveTableFromWorkingGrid();
          InvalidateRect(hwnd, nullptr, FALSE);
          return 0;
        }
        // Auto-scroll gently when dragging near data viewport edges
        const float dataL = body.left + kGridGutterW;
        const float dataT = body.top + kGridColHeaderH;
        const float dataR = body.right - kGridSbSize;
        const float dataB = body.bottom - kGridSbSize;
        if (dp.x > dataR - 12.0f) g->scrollX = std::min(g->maxScrollX, g->scrollX + 18.0f);
        else if (dp.x < dataL + 12.0f) g->scrollX = std::max(0.0f, g->scrollX - 18.0f);
        if (dp.y > dataB - 12.0f) g->scrollY = std::min(g->maxScrollY, g->scrollY + 18.0f);
        else if (dp.y < dataT + 12.0f) g->scrollY = std::max(0.0f, g->scrollY - 18.0f);

        int r = -1, c = -1;
        if (hitTableCellClamped(dp.x, dp.y, r, c)) {
          if (g->gridDrag == AppState::GridDragMode::SelectCells) {
            if (r != g->selEndRow || c != g->selEndCol) {
              g->selEndRow = r;
              g->selEndCol = c;
              InvalidateRect(hwnd, nullptr, FALSE);
            }
          } else if (g->gridDrag == AppState::GridDragMode::SelectRows) {
            if (r != g->selEndRow) {
              g->selEndRow = r;
              g->selEndCol = (int)g->colWidths.size() - 1;
              InvalidateRect(hwnd, nullptr, FALSE);
            }
          } else if (g->gridDrag == AppState::GridDragMode::SelectCols) {
            if (c != g->selEndCol) {
              g->selEndCol = c;
              g->selEndRow = (int)g->grid.size() - 1;
              InvalidateRect(hwnd, nullptr, FALSE);
            }
          } else if (g->gridDrag == AppState::GridDragMode::FillHandle) {
            int sr1 = 0, sc1 = 0, sr2 = 0, sc2 = 0;
            if (getSelectionBounds(sr1, sc1, sr2, sc2)) {
              int dRow = (r > sr2) ? (r - sr2) : ((r < sr1) ? (sr1 - r) : 0);
              int dCol = (c > sc2) ? (c - sc2) : ((c < sc1) ? (sc1 - c) : 0);
              int nr = (dRow >= dCol) ? r : sr2;
              int nc = (dCol > dRow) ? c : sc2;
              if (dRow == 0 && dCol == 0) {
                nr = sr2;
                nc = sc2;
              } else if (dRow >= dCol) {
                nc = sc2;
              } else {
                nr = sr2;
              }
              if (nr != g->fillEndRow || nc != g->fillEndCol) {
                g->fillEndRow = nr;
                g->fillEndCol = nc;
                InvalidateRect(hwnd, nullptr, FALSE);
              }
            }
          }
        }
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
                  (!e.inSidebarScroll || ptInRect(g->layout.modelCardViewport, dp.x, dp.y)) &&
                  dp.x >= e.rect.right - 30.0f &&
                  dp.x <= e.rect.right && dp.y >= e.rect.top && dp.y <= e.rect.bottom;
        if (eh != e.eyeHot) {
          e.eyeHot = eh;
          dirty = true;
        }
      }

      bool sbHot = g->sidebarMaxScrollY > 0.5f &&
                   ptInRect(D2D1::RectF(g->sidebarThumbRect.left - 4.0f, g->sidebarThumbRect.top,
                                        g->sidebarThumbRect.right + 4.0f, g->sidebarThumbRect.bottom),
                            dp.x, dp.y);
      bool vHot = ptInRect(D2D1::RectF(g->vThumbRect.left - 3, g->vThumbRect.top,
                                       g->vThumbRect.right + 3, g->vThumbRect.bottom),
                           dp.x, dp.y);
      bool hHot = ptInRect(D2D1::RectF(g->hThumbRect.left, g->hThumbRect.top - 3,
                                       g->hThumbRect.right, g->hThumbRect.bottom + 3),
                           dp.x, dp.y);
      bool pvHot = (g->previewVThumbRect.bottom > g->previewVThumbRect.top) &&
                   ptInRect(D2D1::RectF(g->previewVThumbRect.left - 5.0f, g->previewVThumbRect.top - 2.0f,
                                        g->previewVThumbRect.right + 4.0f, g->previewVThumbRect.bottom + 2.0f),
                            dp.x, dp.y);
      if (sbHot != g->sidebarThumbHot || vHot != g->vThumbHot || hHot != g->hThumbHot ||
          pvHot != g->previewVThumbHot) {
        g->sidebarThumbHot = sbHot;
        g->vThumbHot = vHot;
        g->hThumbHot = hHot;
        g->previewVThumbHot = pvHot;
        dirty = true;
      }

      bool dzHot = (ctrl < 0) && !g->previewBmp && !g->busy &&
                   ptInRect(g->layout.previewClickZone, dp.x, dp.y);
      if (dzHot != g->previewClickHot) {
        g->previewClickHot = dzHot;
        ensureAnimTimer();
        dirty = true;
      }

      auto inDock = [&](const D2D1_RECT_F& r, bool expanded) -> bool {
        if (r.right <= r.left || r.bottom <= r.top) return false;
        const float pad = expanded ? 6.0f : 2.0f;
        return dp.x >= r.left - pad && dp.x <= r.right + pad &&
               dp.y >= r.top - pad && dp.y <= r.bottom + pad;
      };
      const bool nextPvExp = !g->busy && g->previewBmp && inDock(g->layout.previewZoomDock, g->previewZoomExpanded);
      const bool nextTbExp = !g->busy && !g->grid.empty() && inDock(g->layout.tableZoomDock, g->tableZoomExpanded);
      if (nextPvExp != g->previewZoomExpanded || nextTbExp != g->tableZoomExpanded) {
        g->previewZoomExpanded = nextPvExp;
        g->tableZoomExpanded = nextTbExp;
        layoutUI();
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
      if (g->previewZoomExpanded || g->tableZoomExpanded) {
        g->previewZoomExpanded = false;
        g->tableZoomExpanded = false;
        layoutUI();
        dirty = true;
      }
      if (g->previewClickHot) {
        g->previewClickHot = false;
        ensureAnimTimer();
        dirty = true;
      }
      if (g->hotCaptionBtn != 0 || g->splitterHot || g->sidebarThumbHot || g->vThumbHot ||
          g->hThumbHot || g->previewVThumbHot || g->hoverRow >= 0 || g->hoverCol >= 0 || g->editSliderHot ||
          g->comparePillHot || g->smartBannerApplyHot || g->smartBannerCloseHot ||
          g->previewHoverInImg) {
        g->hotCaptionBtn = 0;
        g->splitterHot = false;
        g->sidebarThumbHot = false;
        g->vThumbHot = false;
        g->hThumbHot = false;
        g->previewVThumbHot = false;
        g->hoverRow = -1;
        g->hoverCol = -1;
        g->editSliderHot = false;
        g->comparePillHot = false;
        g->smartBannerApplyHot = false;
        g->smartBannerCloseHot = false;
        g->previewHoverInImg = false;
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
      if (g->offlineDialogOpen) {
        int b = hitOfflineDialogElement(dp.x, dp.y);
        if (b != kOffHitNone) {
          g->offlineDialogDown = b;
          g->offlineDialogHot = b;
          InvalidateRect(hwnd, nullptr, FALSE);
        } else if (!ptInRect(g->offlineDialogRect, dp.x, dp.y)) {
          closeOfflineDialog();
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

      if (g->sidebarThumbHot) {
        g->sidebarThumbDown = true;
        g->thumbDragOffset = dp.y - g->sidebarThumbRect.top;
        g->openCombo = -1;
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
      if (g->cellEditing) {
        const bool inFormula = ptInRect(g->layout.tableFormulaInput, dp.x, dp.y);
        const bool inInline = !g->cellEditInFormulaBar &&
                              ptInRect(g->activeCellEditorRect, dp.x, dp.y);
        if (inFormula) {
          g->cellEditInFormulaBar = true;
          int pos = computeFormulaBarCaretAtX(dp.x);
          bool shiftDown = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
          g->editCaret = pos;
          if (!shiftDown) g->editSelAnchor = pos;
          g->editDraggingText = true;
          g->caretPhase = true;
          updateImeWindowPosition();
          InvalidateRect(hwnd, nullptr, FALSE);
          return 0;
        }
        if (inInline) {
          int pos = computeInlineEditorCaretAtPoint(dp);
          bool shiftDown = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
          g->editCaret = pos;
          if (!shiftDown) g->editSelAnchor = pos;
          g->editDraggingText = true;
          g->caretPhase = true;
          updateImeWindowPosition();
          InvalidateRect(hwnd, nullptr, FALSE);
          return 0;
        }
        commitCellEdit();
      }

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

      if (g->editBarOpen && !g->busy && g->previewBmp) {
        if (ptInRect(g->layout.previewEditSlider, dp.x, dp.y)) {
          g->editSliderDragging = true;
          applyEditSliderAtX(dp.x);
          InvalidateRect(hwnd, nullptr, FALSE);
          return 0;
        }
      }

      if (ptInRect(g->layout.previewCanvas, dp.x, dp.y)) {
        if (g->previewBmp) {
          if (g->previewVThumbRect.bottom > g->previewVThumbRect.top &&
              ptInRect(D2D1::RectF(g->previewVThumbRect.left - 5.0f, g->previewVThumbRect.top - 2.0f,
                                   g->previewVThumbRect.right + 4.0f, g->previewVThumbRect.bottom + 2.0f),
                       dp.x, dp.y)) {
            g->previewVThumbDown = true;
            g->previewVThumbDragOff = dp.y - g->previewVThumbRect.top;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
          }
          if (!g->busy && ptInRect(g->layout.previewComparePill, dp.x, dp.y)) {
            g->compareSplitMode = !g->compareSplitMode;
            g->editCompareHolding = false;
            ReleaseCapture();
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
          }
          if (!g->busy && ptInRect(g->layout.previewSmartApplyBtn, dp.x, dp.y)) {
            ReleaseCapture();
            applySmartBannerToAll();
            return 0;
          }
          if (!g->busy && ptInRect(g->layout.previewSmartCloseBtn, dp.x, dp.y)) {
            g->smartBannerKind = AppState::SmartBannerKind::None;
            g->smartBannerText.clear();
            ReleaseCapture();
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
          }
          if (ptInRect(g->layout.previewSmartBanner, dp.x, dp.y)) {
            ReleaseCapture();
            return 0;
          }
          if (ptInRect(g->layout.previewZoomDock, dp.x, dp.y) ||
              ptInRect(g->layout.previewPageDock, dp.x, dp.y)) {
            ReleaseCapture();
            return 0;
          }
          // Drag vertical split-screen compare divider if near the divider line
          if (g->compareSplitMode && !g->editCompareHolding &&
              g->editTool != AppState::EditTool::Crop && g->imageCleanup.isActive()) {
            const D2D1_RECT_F dst = previewImageDestRect();
            const float splitX =
                dst.left + std::clamp(g->compareSplitX, 0.05f, 0.95f) * (dst.right - dst.left);
            if (std::fabs(dp.x - splitX) <= 16.0f && dp.y >= dst.top && dp.y <= dst.bottom) {
              g->compareSplitDragging = true;
              return 0;
            }
          }
          if (g->layoutBarOpen && !g->busy && !g->docxConverting && !g->spacePanActive) {
            float nx = 0.0f, ny = 0.0f;
            if (dipToPreviewNorm(dp, &nx, &ny, /*clampToImage=*/false)) {
              AppState::CropDragMode mode = AppState::CropDragMode::NewBox;
              const int hitIdx = hitLayoutBoxHandle(dp, &mode);
              pushLayoutUndo();
              g->layoutStartNorm = D2D1::Point2F(nx, ny);
              if (hitIdx >= 0) {
                g->selectedLayoutBox = hitIdx;
                g->layoutDragMode = mode;
                const auto& b = g->docLayoutBoxes[(size_t)hitIdx];
                g->layoutOrigBox = D2D1::RectF((float)b.x0, (float)b.y0, (float)b.x1, (float)b.y1);
              } else {
                tr::DocLayoutBox nb;
                nb.pageIndex = currentLayoutPageIndex();
                nb.x0 = nb.x1 = nx;
                nb.y0 = nb.y1 = ny;
                nb.kind = g->activeLayoutDrawKind;
                nb.readingOrder = (int)g->docLayoutBoxes.size();
                g->docLayoutBoxes.push_back(std::move(nb));
                g->selectedLayoutBox = (int)g->docLayoutBoxes.size() - 1;
                g->layoutDragMode = AppState::CropDragMode::NewBox;
              }
              g->layoutDragging = true;
              syncControlStates();
              InvalidateRect(hwnd, nullptr, FALSE);
              return 0;
            }
          }
          if (g->editBarOpen && !g->busy && !g->spacePanActive &&
              g->editTool != AppState::EditTool::Pan) {
            float nx = 0.0f, ny = 0.0f;
            if (dipToPreviewNorm(dp, &nx, &ny, /*clampToImage=*/false)) {
              if (isEditBrushTool()) {
                pushEditUndo();
                tr::CleanupStroke st;
                if (g->editTool == AppState::EditTool::PickWatermark) {
                  st.kind = tr::CleanupStrokeKind::PickWatermark;
                  st.radiusNorm = 0.006f;
                } else if (g->editTool == AppState::EditTool::SmartBrush) {
                  st.kind = tr::CleanupStrokeKind::SmartErase;
                  st.radiusNorm = g->editBrushRadiusNorm;
                } else {
                  st.kind = tr::CleanupStrokeKind::Erase;
                  st.radiusNorm = g->editBrushRadiusNorm;
                }
                st.pts.emplace_back(nx, ny);
                g->imageCleanup.strokes.push_back(std::move(st));
                g->editingStroke = true;
                g->rightRestoringStroke = false;
                g->editCompareHolding = false;
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
              }
              if (g->editTool == AppState::EditTool::Crop) {
                AppState::CropDragMode mode = hitCropHandle(dp);
                g->cropStartNorm = D2D1::Point2F(nx, ny);
                if (mode != AppState::CropDragMode::None) {
                  g->cropDragMode = mode;
                  g->cropOrigBox = D2D1::RectF(g->imageCleanup.cropX0, g->imageCleanup.cropY0,
                                               g->imageCleanup.cropX1, g->imageCleanup.cropY1);
                } else {
                  g->cropDragMode = AppState::CropDragMode::NewBox;
                  g->imageCleanup.hasCrop = true;
                  g->imageCleanup.cropX0 = g->imageCleanup.cropX1 = nx;
                  g->imageCleanup.cropY0 = g->imageCleanup.cropY1 = ny;
                }
                g->editingCrop = true;
                g->editCompareHolding = false;
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
              }
            }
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

      if (!g->busy && !g->grid.empty()) {
        if (ptInRect(g->layout.tableZoomDock, dp.x, dp.y)) {
          ReleaseCapture();
          return 0;
        }
        const bool shiftDown = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        if (ptInRect(g->layout.tableFormulaInput, dp.x, dp.y)) {
          int r = (g->selRow >= 0 && g->selRow < (int)g->grid.size()) ? g->selRow : 0;
          int c = (g->selCol >= 0 && g->selCol < (int)g->colWidths.size()) ? g->selCol : 0;
          beginCellEdit(r, c, /*clearFirst=*/false, /*inFormulaBar=*/true, -1);
          int pos = computeFormulaBarCaretAtX(dp.x);
          g->editCaret = g->editSelAnchor = pos;
          g->editDraggingText = true;
          updateImeWindowPosition();
          InvalidateRect(hwnd, nullptr, FALSE);
          return 0;
        }
        int resizeIdx = -1;
        if (hitTableColResizeBorder(dp.x, dp.y, resizeIdx)) {
          g->gridDrag = AppState::GridDragMode::ResizeCol;
          g->resizeIndex = resizeIdx;
          g->resizeStartDip = dp.x;
          g->resizeStartSize = g->colWidths[(size_t)resizeIdx];
          g->resizePushedUndo = false;
          return 0;
        }
        if (hitTableRowResizeBorder(dp.x, dp.y, resizeIdx)) {
          g->gridDrag = AppState::GridDragMode::ResizeRow;
          g->resizeIndex = resizeIdx;
          g->resizeStartDip = dp.y;
          g->resizeStartSize = g->rowHeights[(size_t)resizeIdx];
          g->resizePushedUndo = false;
          return 0;
        }
        if (hitTableFillHandle(dp.x, dp.y)) {
          int sr1 = 0, sc1 = 0, sr2 = 0, sc2 = 0;
          if (getSelectionBounds(sr1, sc1, sr2, sc2)) {
            g->gridDrag = AppState::GridDragMode::FillHandle;
            g->fillEndRow = sr2;
            g->fillEndCol = sc2;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
          }
        }
        if (hitTableCorner(dp.x, dp.y)) {
          g->selRow = 0;
          g->selCol = 0;
          g->selEndRow = (int)g->grid.size() - 1;
          g->selEndCol = (int)g->colWidths.size() - 1;
          InvalidateRect(hwnd, nullptr, FALSE);
          return 0;
        }
        int hdrIdx = -1;
        if (hitTableColHeader(dp.x, dp.y, hdrIdx)) {
          if (shiftDown && g->selCol >= 0) {
            g->selRow = 0;
            g->selEndRow = (int)g->grid.size() - 1;
            g->selEndCol = hdrIdx;
          } else {
            g->selRow = 0;
            g->selEndRow = (int)g->grid.size() - 1;
            g->selCol = g->selEndCol = hdrIdx;
          }
          g->gridDrag = AppState::GridDragMode::SelectCols;
          InvalidateRect(hwnd, nullptr, FALSE);
          return 0;
        }
        if (hitTableRowHeader(dp.x, dp.y, hdrIdx)) {
          if (shiftDown && g->selRow >= 0) {
            g->selCol = 0;
            g->selEndCol = (int)g->colWidths.size() - 1;
            g->selEndRow = hdrIdx;
          } else {
            g->selCol = 0;
            g->selEndCol = (int)g->colWidths.size() - 1;
            g->selRow = g->selEndRow = hdrIdx;
          }
          g->gridDrag = AppState::GridDragMode::SelectRows;
          InvalidateRect(hwnd, nullptr, FALSE);
          return 0;
        }
        int r = -1, c = -1;
        if (hitTableCell(dp.x, dp.y, r, c)) {
          if (shiftDown && g->selRow >= 0 && g->selCol >= 0) {
            g->selEndRow = r;
            g->selEndCol = c;
          } else {
            g->selRow = g->selEndRow = r;
            g->selCol = g->selEndCol = c;
          }
          g->gridDrag = AppState::GridDragMode::SelectCells;
          SetFocus(hwnd);
          InvalidateRect(hwnd, nullptr, FALSE);
          return 0;
        }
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
      if (g->closeDialogOpen || g->updateDialogOpen || g->offlineDialogOpen || g->settingsOpen)
        return 0;
      POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
      D2D1_POINT_2F dp = clientPxToDip(pt);
      if (ptInRect(g->layout.previewCanvas, dp.x, dp.y) && g->previewBmp) {
        if (ptInRect(g->layout.previewZoomDock, dp.x, dp.y) ||
            ptInRect(g->layout.previewPageDock, dp.x, dp.y)) return 0;
        if (g->editBarOpen && g->editTool != AppState::EditTool::Pan) return 0;
        if (g->layoutBarOpen) return 0;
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
      if (g->cellEditing) {
        if ((g->cellEditInFormulaBar && ptInRect(g->layout.tableFormulaInput, dp.x, dp.y)) ||
            (!g->cellEditInFormulaBar && ptInRect(g->activeCellEditorRect, dp.x, dp.y))) {
          g->editSelAnchor = 0;
          g->editCaret = (int)g->editText.size();
          InvalidateRect(hwnd, nullptr, FALSE);
          return 0;
        }
        commitCellEdit();
      }
      int resizeIdx = -1;
      if (hitTableColResizeBorder(dp.x, dp.y, resizeIdx)) {
        autoFitColumnWidth(resizeIdx);
        return 0;
      }
      if (hitTableRowResizeBorder(dp.x, dp.y, resizeIdx)) {
        autoFitRowHeight(resizeIdx);
        return 0;
      }
      int r = -1, c = -1;
      if (hitTableCell(dp.x, dp.y, r, c) && c < (int)g->grid[r].size()) {
        beginCellEdit(r, c, /*clearFirst=*/false, /*inFormulaBar=*/false, -1);
        return 0;
      }
      return 0;
    }

    case WM_RBUTTONDOWN: {
      if (g->closeDialogOpen || g->updateDialogOpen || g->offlineDialogOpen || g->settingsOpen ||
          g->inputModal.open)
        return 0;
      POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
      D2D1_POINT_2F dp = clientPxToDip(pt);
      if (g->layoutBarOpen && !g->busy && g->previewBmp &&
          ptInRect(g->layout.previewCanvas, dp.x, dp.y) &&
          !ptInRect(g->layout.previewZoomDock, dp.x, dp.y) &&
          !ptInRect(g->layout.previewPageDock, dp.x, dp.y)) {
        AppState::CropDragMode mode = AppState::CropDragMode::None;
        const int hitIdx = hitLayoutBoxHandle(dp, &mode);
        if (hitIdx >= 0 && hitIdx < (int)g->docLayoutBoxes.size()) {
          pushLayoutUndo();
          g->selectedLayoutBox = hitIdx;
          g->docLayoutBoxes[(size_t)hitIdx].kind =
              layoutKindNext(g->docLayoutBoxes[(size_t)hitIdx].kind);
          g->activeLayoutDrawKind = g->docLayoutBoxes[(size_t)hitIdx].kind;
          syncControlStates();
          InvalidateRect(hwnd, nullptr, FALSE);
          return 0;
        }
      }
      if (g->editBarOpen && !g->busy && g->previewBmp && isEditBrushTool() &&
          ptInRect(g->layout.previewCanvas, dp.x, dp.y) &&
          !ptInRect(g->layout.previewZoomDock, dp.x, dp.y) &&
          !ptInRect(g->layout.previewPageDock, dp.x, dp.y)) {
        float nx = 0.0f, ny = 0.0f;
        if (dipToPreviewNorm(dp, &nx, &ny, /*clampToImage=*/false)) {
          SetCapture(hwnd);
          pushEditUndo();
          tr::CleanupStroke st;
          st.kind = tr::CleanupStrokeKind::Protect;
          st.radiusNorm = g->editBrushRadiusNorm;
          st.pts.emplace_back(nx, ny);
          g->imageCleanup.strokes.push_back(std::move(st));
          g->editingStroke = true;
          g->rightRestoringStroke = true;
          g->editCompareHolding = false;
          g->previewHoverDip = dp;
          g->previewHoverInImg = true;
          InvalidateRect(hwnd, nullptr, FALSE);
          return 0;
        }
      }
      return 0;
    }

    case WM_RBUTTONUP: {
      if (g->closeDialogOpen || g->updateDialogOpen || g->offlineDialogOpen || g->settingsOpen ||
          g->inputModal.open)
        return 0;
      if (g->editingStroke && g->rightRestoringStroke) {
        g->editingStroke = false;
        g->rightRestoringStroke = false;
        ReleaseCapture();
        rebuildEditedPreviewBitmap();
        syncControlStates();
        layoutUI();
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }
      POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
      D2D1_POINT_2F dp = clientPxToDip(pt);
      if (!g->busy && !g->grid.empty()) {
        if (g->cellEditing) commitCellEdit();
        int r = -1, c = -1;
        int hdrIdx = -1;
        bool showMenu = false;
        if (hitTableRowHeader(dp.x, dp.y, hdrIdx)) {
          int r1 = -1, c1 = -1, r2 = -1, c2 = -1;
          if (!getSelectionBounds(r1, c1, r2, c2) || hdrIdx < r1 || hdrIdx > r2 ||
              c1 != 0 || c2 != (int)g->colWidths.size() - 1) {
            g->selRow = g->selEndRow = hdrIdx;
            g->selCol = 0;
            g->selEndCol = (int)g->colWidths.size() - 1;
          }
          r = hdrIdx;
          c = 0;
          showMenu = true;
        } else if (hitTableColHeader(dp.x, dp.y, hdrIdx)) {
          int r1 = -1, c1 = -1, r2 = -1, c2 = -1;
          if (!getSelectionBounds(r1, c1, r2, c2) || hdrIdx < c1 || hdrIdx > c2 ||
              r1 != 0 || r2 != (int)g->grid.size() - 1) {
            g->selCol = g->selEndCol = hdrIdx;
            g->selRow = 0;
            g->selEndRow = (int)g->grid.size() - 1;
          }
          r = 0;
          c = hdrIdx;
          showMenu = true;
        } else if (hitTableCell(dp.x, dp.y, r, c)) {
          int r1 = -1, c1 = -1, r2 = -1, c2 = -1;
          if (!getSelectionBounds(r1, c1, r2, c2) || r < r1 || r > r2 || c < c1 || c > c2) {
            g->selRow = g->selEndRow = r;
            g->selCol = g->selEndCol = c;
          }
          showMenu = true;
        }
        if (showMenu) {
          InvalidateRect(hwnd, nullptr, FALSE);
          POINT screenPt = pt;
          ClientToScreen(hwnd, &screenPt);
          showTableCellContextMenu(r, c, screenPt);
          return 0;
        }
      }
      return 0;
    }

    case WM_MBUTTONDOWN: {
      if (g->closeDialogOpen || g->updateDialogOpen || g->offlineDialogOpen || g->settingsOpen ||
          g->inputModal.open)
        return 0;
      POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
      D2D1_POINT_2F dp = clientPxToDip(pt);
      if (g->previewBmp && ptInRect(g->layout.previewCanvas, dp.x, dp.y)) {
        SetCapture(hwnd);
        g->panningPreview = true;
        g->middlePanDragged = false;
        g->panStartPt = pt;
        g->panStartX = g->previewPanX;
        g->panStartY = g->previewPanY;
        InvalidateRect(hwnd, nullptr, FALSE);
      }
      return 0;
    }

    case WM_MBUTTONUP: {
      if (g->panningPreview) {
        const bool wasQuickClick = !g->middlePanDragged;
        g->panningPreview = false;
        g->middlePanDragged = false;
        ReleaseCapture();
        if (wasQuickClick) {
          onCommand(kCtrlZoomFit);
        }
        InvalidateRect(hwnd, nullptr, FALSE);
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
      if (g->offlineDialogOpen) {
        POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
        D2D1_POINT_2F dp = clientPxToDip(pt);
        int b = hitOfflineDialogElement(dp.x, dp.y);
        int down = g->offlineDialogDown;
        g->offlineDialogDown = kOffHitNone;
        ReleaseCapture();
        if (b != kOffHitNone && b == down) {
          if (b == kOffHitClose) {
            closeOfflineDialog();
          } else if (b >= kOffHitQuickBase && b < kOffHitQuickBase + kOffQuickCount) {
            applyOfflineQuickPreset(b - kOffHitQuickBase);
          } else if (b >= kOffHitModelBase &&
                     b < kOffHitModelBase + static_cast<int>(g->offlineModelItems.size())) {
            const size_t idx = static_cast<size_t>(b - kOffHitModelBase);
            if (idx < g->offlineModelChecked.size()) {
              g->offlineModelChecked[idx] = !g->offlineModelChecked[idx];
              refreshOfflinePlanFromChecks();
            }
          } else if (b >= kOffHitFormatBase && b < kOffHitFormatBase + 2) {
            g->offlineFormat = static_cast<tr::OfflineOutputFormat>(b - kOffHitFormatBase);
          } else if (b == kOffHitPrimary) {
            switch (g->offlinePhase) {
              case OfflineDialogPhase::Config:
                if (hasOfflineModelsSelected()) startOfflineBuild();
                break;
              case OfflineDialogPhase::Running:
                cancelOfflineBuild();
                break;
              case OfflineDialogPhase::Done:
                revealOfflineOutput();
                break;
              case OfflineDialogPhase::Error:
                g->offlinePhase = OfflineDialogPhase::Config;
                g->offlineErrorMessage.clear();
                refreshOfflinePlans();
                layoutModals();
                break;
            }
          } else if (b == kOffHitSecondary) {
            closeOfflineDialog();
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
              saveHotkeySettings();
            }
          } else if (b == kSetHitResetAll) {
            resetCurrentSettingsTab();
          } else if (b >= kSetHitEnhanceBase && b < kSetHitEnhanceBase + kEnhanceItemCount) {
            toggleEnhanceOption(g->enhance.*(kEnhanceItems[b - kSetHitEnhanceBase].field));
          } else if (b == kSetHitWatermarkTextFilter) {
            std::wstring entered;
            if (runInputModal(hwnd, IconKind::Document, L"自定义水印文字过滤",
                              L"输入识别后自动从单元格剔除的水印词（逗号、分号分隔，支持 /正则/，留空清空）：",
                              L"例如：内部资料, 机密, /\\bCONFIDENTIAL\\b/",
                              utf8ToWide(g->watermarkTextFilter), L"", L"保存", L"取消",
                              false, false, false, 0, 0, &entered)) {
              g->watermarkTextFilter = wideToUtf8(trimWide(entered));
              saveHotkeySettings();
              if (g->watermarkTextFilter.empty()) {
                setInfoBar(InfoSeverity::Info, L"已清空自定义水印文字过滤规则。");
              } else {
                setInfoBar(InfoSeverity::Success,
                           L"已保存水印文字过滤规则，将在下次识别后自动剔除匹配文字。");
              }
            }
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
          } else if (b >= kSetHitPdfDpiBase && b < kSetHitPdfDpiBase + 5) {
            const int segIdx = b - kSetHitPdfDpiBase;
            if (segIdx == 4) {
              std::wstring entered;
              if (runInputModal(hwnd, IconKind::Document, L"自定义 PDF 渲染分辨率 (DPI)",
                                L"输入 72～600 之间的整数 DPI（A4 极小字可设 450～600，A3 推荐 300～450）：",
                                L"例如：450", std::to_wstring(g->pdfOpts.dpi), L"", L"确定", L"取消",
                                false, false, false, 0, 0, &entered)) {
                const int d = _wtoi(trimWide(entered).c_str());
                if (d >= tr::kPdfDpiMin && d <= tr::kPdfDpiMax) {
                  g->pdfOpts.dpi = d;
                  saveHotkeySettings();
                  setInfoBar(InfoSeverity::Success,
                             L"已将 PDF 渲染分辨率设为 " + std::to_wstring(d) + L" DPI。");
                } else {
                  setInfoBar(InfoSeverity::Warning, L"请输入 72～600 之间的有效整数 DPI。");
                }
              }
            } else {
              g->pdfOpts.dpi = segIndexToPdfDpi(segIdx);
              saveHotkeySettings();
            }
          } else if (b >= kSetHitPdfMaxEdgeBase && b < kSetHitPdfMaxEdgeBase + 5) {
            const int segIdx = b - kSetHitPdfMaxEdgeBase;
            if (segIdx == 4) {
              std::wstring entered;
              if (runInputModal(hwnd, IconKind::Document, L"自定义最大长边像素上限",
                                L"输入 0（自动按 DPI 与 64MP 内存预算）或 512～12000 之间的整数像素：",
                                L"例如：0 或 8000", std::to_wstring(g->pdfOpts.maxLongEdgePx),
                                L"", L"确定", L"取消", false, false, false, 0, 0, &entered)) {
                const std::wstring trimmed = trimWide(entered);
                const int px = trimmed.empty() ? 0 : _wtoi(trimmed.c_str());
                if (px == 0 || (px >= tr::kPdfMaxEdgeMin && px <= tr::kPdfMaxEdgeMax)) {
                  g->pdfOpts.maxLongEdgePx = px;
                  saveHotkeySettings();
                  setInfoBar(InfoSeverity::Success,
                             px == 0 ? L"已将最大长边像素上限设为自动（跟随 DPI 与内存预算）。"
                                     : L"已将最大长边像素上限设为 " + std::to_wstring(px) + L" px。");
                } else {
                  setInfoBar(InfoSeverity::Warning,
                             L"请输入 0（自动）或 512～12000 之间的有效像素值。");
                }
              }
            } else {
              g->pdfOpts.maxLongEdgePx = segIndexToPdfMaxEdge(segIdx);
              saveHotkeySettings();
            }
          } else if (b >= kSetHitPdfTilingBase && b < kSetHitPdfTilingBase + 3) {
            g->pdfOpts.detTiling = static_cast<tr::DetTilingMode>(b - kSetHitPdfTilingBase);
            saveHotkeySettings();
          } else if (b == kSetHitPdfRoiSupersample) {
            g->pdfOpts.roiSupersample = !g->pdfOpts.roiSupersample;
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
          } else if (b == kSetHitXlsxVerifySums) {
            g->xlsxVerifySums = !g->xlsxVerifySums;
            saveHotkeySettings();
          } else if (b == kSetHitAutoCheckUpdate) {
            g->autoCheckUpdate = !g->autoCheckUpdate;
            saveHotkeySettings();
          } else if (b == kSetHitNotifyWhenBackground) {
            g->notifyWhenBackground = !g->notifyWhenBackground;
            saveHotkeySettings();
          } else if (b == kSetHitOfflineExport) {
            openOfflineDialog();
            return 0;
          } else if (b >= kSetHitCloseActionBase && b < kSetHitCloseActionBase + 3) {
            g->closeAction = b - kSetHitCloseActionBase;
          } else if (b >= kSetHitThemeModeBase && b < kSetHitThemeModeBase + 3) {
            applyThemeMode(b - kSetHitThemeModeBase, true);
          } else if (b >= kSetHitPreviewWheelBase && b < kSetHitPreviewWheelBase + 2) {
            g->previewWheelMode = b - kSetHitPreviewWheelBase;
            saveHotkeySettings();
          } else if (b >= kSetHitCachePolicyBase && b < kSetHitCachePolicyBase + 3) {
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
      const bool finishedEditTextDrag = g->editDraggingText;
      const AppState::GridDragMode finishedGridDrag = g->gridDrag;
      bool wasAuxDrag = g->splitterDragging || g->panningPreview || g->sidebarThumbDown ||
                        g->vThumbDown || g->hThumbDown || g->previewVThumbDown ||
                        g->editingStroke || g->editingCrop || g->layoutDragging ||
                        g->editSliderDragging || g->compareSplitDragging || g->editCompareHolding ||
                        finishedEditTextDrag || (finishedGridDrag != AppState::GridDragMode::None);
      const bool finishedStroke = g->editingStroke;
      const bool finishedCrop = g->editingCrop;
      const bool finishedLayoutDrag = g->layoutDragging;
      const AppState::CropDragMode finishedLayoutMode = g->layoutDragMode;
      const bool finishedCompare = g->editCompareHolding;
      const bool finishedPersistedDrag =
          g->splitterDragging || g->editSliderDragging || g->compareSplitDragging;
      g->activeCtrl = -1;
      g->splitterDragging = false;
      g->panningPreview = false;
      g->editingStroke = false;
      g->rightRestoringStroke = false;
      g->editingCrop = false;
      g->cropDragMode = AppState::CropDragMode::None;
      g->layoutDragging = false;
      g->layoutDragMode = AppState::CropDragMode::None;
      g->editSliderDragging = false;
      g->compareSplitDragging = false;
      g->editCompareHolding = false;
      g->sidebarThumbDown = false;
      g->vThumbDown = false;
      g->hThumbDown = false;
      g->previewVThumbDown = false;
      g->editDraggingText = false;
      g->gridDrag = AppState::GridDragMode::None;
      g->resizeIndex = -1;
      g->resizePushedUndo = false;
      ReleaseCapture();
      if (finishedGridDrag == AppState::GridDragMode::FillHandle) {
        int sr1 = 0, sc1 = 0, sr2 = 0, sc2 = 0;
        if (getSelectionBounds(sr1, sc1, sr2, sc2) && g->fillEndRow >= 0 && g->fillEndCol >= 0) {
          int dr1 = std::min(sr1, g->fillEndRow);
          int dr2 = std::max(sr2, g->fillEndRow);
          int dc1 = std::min(sc1, g->fillEndCol);
          int dc2 = std::max(sc2, g->fillEndCol);
          if (dr1 != sr1 || dr2 != sr2 || dc1 != sc1 || dc2 != sc2) {
            tr::table_edit::TableSnapshot before = captureTableSnapshot();
            if (tr::table_edit::fillRangeFromSource(g->grid, g->spans, sr1, sc1, sr2, sc2,
                                                    dr1, dc1, dr2, dc2)) {
              g->tableUndoStack.push_back(std::move(before));
              if (g->tableUndoStack.size() > 80) {
                g->tableUndoStack.erase(g->tableUndoStack.begin());
              }
              g->tableRedoStack.clear();
              ensureWorkingMetaAligned();
              for (int r = dr1; r <= dr2; ++r) {
                for (int c = dc1; c <= dc2; ++c) {
                  if (r >= sr1 && r <= sr2 && c >= sc1 && c <= sc2) continue;
                  if (r < (int)g->grid.size() && c < (int)g->grid[(size_t)r].size()) {
                    g->cellMeta[(size_t)r][(size_t)c].onTextModified(g->grid[(size_t)r][(size_t)c]);
                  }
                }
              }
              g->selRow = dr1;
              g->selCol = dc1;
              g->selEndRow = dr2;
              g->selEndCol = dc2;
              syncActiveTableFromWorkingGrid();
              markWorkspaceDirty();
              syncControlStates();
              setInfoBar(InfoSeverity::Success, L"已自动填充区域 " + formatSelectionCoord() + L"。");
            }
          }
        }
        g->fillEndRow = g->fillEndCol = -1;
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }
      if (finishedCompare && ctrl >= 0 && ctrl < (int)g->controls.size()) {
        g->controls[ctrl].down = false;
      }

      if (wasAuxDrag) {
        if (finishedPersistedDrag) saveHotkeySettings();
        if (finishedStroke) {
          bool cleanupChanged = true;
          if (!g->imageCleanup.strokes.empty() &&
              g->imageCleanup.strokes.back().kind == tr::CleanupStrokeKind::PickWatermark) {
            const tr::CleanupStroke pickSt = g->imageCleanup.strokes.back();
            g->imageCleanup.strokes.pop_back();
            tr::WatermarkSample wmSample;
            if (ensurePreviewCleanupCache() &&
                tr::extractWatermarkSampleFromStroke(g->previewCleanupCache, pickSt, &wmSample,
                                                     /*connectedOnly=*/true) &&
                wmSample.valid) {
              g->imageCleanup.watermarkSamples.push_back(wmSample);
              const std::wstring rgbTxt =
                  L"RGB(" + std::to_wstring(wmSample.seedR) + L"," +
                  std::to_wstring(wmSample.seedG) + L"," + std::to_wstring(wmSample.seedB) + L")";
              g->smartBannerKind = AppState::SmartBannerKind::Watermark;
              g->smartBannerWmSample = wmSample;
              g->smartBannerText = L"已按 " + rgbTxt + L" 连续去除水印块";
            } else {
              if (!g->editUndoStack.empty()) g->editUndoStack.pop_back();
              g->smartBannerKind = AppState::SmartBannerKind::Notice;
              g->smartBannerText =
                  L"未在所选位置检测到明显水印像素，请直接点在水印笔画或色块上。";
              cleanupChanged = false;
            }
          } else if (!g->imageCleanup.strokes.empty() &&
                     g->imageCleanup.strokes.back().kind == tr::CleanupStrokeKind::SmartErase &&
                     ensurePreviewCleanupCache()) {
            // Classify SmartErase stroke and offer a 1-click "应用到全图" banner using its sample.
            auto& st = g->imageCleanup.strokes.back();
            const tr::SmartStrokeType stType = tr::analyzeSmartStroke(g->previewCleanupCache, &st);
            if (stType == tr::SmartStrokeType::RedStamp && !g->imageCleanup.autoRedStamp) {
              g->smartBannerKind = AppState::SmartBannerKind::RedStamp;
              g->smartBannerText = L"已消除局部红章";
            } else if (stType == tr::SmartStrokeType::ColorSample) {
              g->smartBannerKind = AppState::SmartBannerKind::ColorSample;
              g->smartBannerSample = st.smartSample;
              g->smartBannerWmSample = st.smartWmSample;
              g->smartBannerText = L"已消除局部彩色印章/水印";
            } else if (stType == tr::SmartStrokeType::Watermark) {
              g->smartBannerKind = AppState::SmartBannerKind::Watermark;
              g->smartBannerWmSample = st.smartWmSample;
              g->smartBannerText = L"已消除局部水印";
            }
          }
          if (cleanupChanged) {
            rebuildEditedPreviewBitmap();
            syncControlStates();
            layoutUI();
          }
        } else if (finishedLayoutDrag) {
          if (finishedLayoutMode == AppState::CropDragMode::NewBox &&
              g->selectedLayoutBox >= 0 &&
              g->selectedLayoutBox < (int)g->docLayoutBoxes.size()) {
            const auto& b = g->docLayoutBoxes[(size_t)g->selectedLayoutBox];
            if ((b.x1 - b.x0) < 0.012 || (b.y1 - b.y0) < 0.010) {
              g->docLayoutBoxes.erase(g->docLayoutBoxes.begin() + g->selectedLayoutBox);
              g->selectedLayoutBox = -1;
              if (!g->layoutUndoStack.empty()) g->layoutUndoStack.pop_back();
            }
          }
          syncControlStates();
        } else if (finishedCrop) {
          if (!g->imageCleanup.hasValidCrop()) {
            g->imageCleanup.cropX0 = 0.04f;
            g->imageCleanup.cropY0 = 0.04f;
            g->imageCleanup.cropX1 = 0.96f;
            g->imageCleanup.cropY1 = 0.96f;
          }
          syncControlStates();
          layoutUI();
        }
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
      g->editingStroke = false;
      g->rightRestoringStroke = false;
      g->editingCrop = false;
      g->cropDragMode = AppState::CropDragMode::None;
      g->layoutDragging = false;
      g->layoutDragMode = AppState::CropDragMode::None;
      g->editSliderDragging = false;
      g->compareSplitDragging = false;
      g->editCompareHolding = false;
      g->sidebarThumbDown = false;
      g->vThumbDown = false;
      g->hThumbDown = false;
      g->previewVThumbDown = false;
      for (Ctrl& c : g->controls) c.down = false;
      return 0;

    case WM_MOUSEWHEEL: {
      if (g->settingsOpen) {
        if (g->settingsTab == kSettingsTabEnhance && g->settingsEnhanceMaxScrollY > 0.5f) {
          POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
          ScreenToClient(hwnd, &pt);
          D2D1_POINT_2F dp = clientPxToDip(pt);
          if (ptInRect(g->settingsEnhanceViewport, dp.x, dp.y)) {
            int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            float step = (delta > 0 ? -1.0f : 1.0f) * 56.0f;
            float next =
                std::clamp(g->settingsEnhanceScrollY + step, 0.0f, g->settingsEnhanceMaxScrollY);
            if (next != g->settingsEnhanceScrollY) {
              g->settingsEnhanceScrollY = next;
              layoutModals();
              g->settingsHot = hitSettingsElement(dp.x, dp.y);
              InvalidateRect(hwnd, nullptr, FALSE);
            }
          }
        } else if (g->settingsTab == kSettingsTabPdf && g->settingsPdfMaxScrollY > 0.5f) {
          POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
          ScreenToClient(hwnd, &pt);
          D2D1_POINT_2F dp = clientPxToDip(pt);
          if (ptInRect(g->settingsPdfViewport, dp.x, dp.y)) {
            int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            float step = (delta > 0 ? -1.0f : 1.0f) * 56.0f;
            float next =
                std::clamp(g->settingsPdfScrollY + step, 0.0f, g->settingsPdfMaxScrollY);
            if (next != g->settingsPdfScrollY) {
              g->settingsPdfScrollY = next;
              layoutModals();
              g->settingsHot = hitSettingsElement(dp.x, dp.y);
              InvalidateRect(hwnd, nullptr, FALSE);
            }
          }
        } else if (g->settingsTab == kSettingsTabGeneral && g->settingsGeneralMaxScrollY > 0.5f) {
          POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
          ScreenToClient(hwnd, &pt);
          D2D1_POINT_2F dp = clientPxToDip(pt);
          if (ptInRect(g->settingsGeneralViewport, dp.x, dp.y)) {
            int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            float step = (delta > 0 ? -1.0f : 1.0f) * 56.0f;
            float next =
                std::clamp(g->settingsGeneralScrollY + step, 0.0f, g->settingsGeneralMaxScrollY);
            if (next != g->settingsGeneralScrollY) {
              g->settingsGeneralScrollY = next;
              layoutModals();
              g->settingsHot = hitSettingsElement(dp.x, dp.y);
              InvalidateRect(hwnd, nullptr, FALSE);
            }
          }
        }
        return 0;
      }
      if (g->offlineDialogOpen) {
        if (g->offlinePhase == OfflineDialogPhase::Config && g->offlineModelMaxScrollY > 0.5f) {
          POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
          ScreenToClient(hwnd, &pt);
          D2D1_POINT_2F dp = clientPxToDip(pt);
          if (ptInRect(g->offlineModelViewport, dp.x, dp.y)) {
            int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            float step = (delta > 0 ? -1.0f : 1.0f) * 52.0f;
            float next =
                std::clamp(g->offlineModelScrollY + step, 0.0f, g->offlineModelMaxScrollY);
            if (next != g->offlineModelScrollY) {
              g->offlineModelScrollY = next;
              layoutModals();
              g->offlineDialogHot = hitOfflineDialogElement(dp.x, dp.y);
              InvalidateRect(hwnd, nullptr, FALSE);
            }
          }
        }
        return 0;
      }
      if (g->closeDialogOpen || g->updateDialogOpen || g->inputModal.open) return 0;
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

      if (g->sidebarMaxScrollY > 0.5f && ptInRect(g->layout.modelCard, dp.x, dp.y)) {
        float step = (delta > 0 ? -1.0f : 1.0f) * 48.0f;
        float next = std::clamp(g->sidebarScrollY + step, 0.0f, g->sidebarMaxScrollY);
        if (next != g->sidebarScrollY) {
          g->sidebarScrollY = next;
          g->openCombo = -1;
          layoutUI();
          InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
      }

      if (g->previewBmp && ptInRect(g->layout.previewCanvas, dp.x, dp.y)) {
        const bool ctrlDown = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        const bool shiftDown = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        const bool altDown = (GetKeyState(VK_MENU) & 0x8000) != 0;
        if (shiftDown && g->editBarOpen && isEditBrushTool()) {
          g->editBrushRadiusNorm =
              std::clamp(g->editBrushRadiusNorm + (delta > 0 ? 0.004f : -0.004f), 0.006f, 0.080f);
          saveHotkeySettings();
          InvalidateRect(hwnd, nullptr, FALSE);
          return 0;
        }
        const D2D1_RECT_F stage = previewStageRect(g->layout.previewCanvas);
        const D2D1_RECT_F dst = previewImageDestRect();
        const float stageW = std::max(1.0f, stage.right - stage.left);
        const float dw = dst.right - dst.left;
        if (shiftDown) {
          if (dw > stageW + 4.0f) {
            g->previewPanX += (delta > 0 ? 1.0f : -1.0f) * 110.0f;
            clampPreviewPan();
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
          }
          if (g->pdfPageCount > 1) {
            navigatePdfPage(g->pdfCurrentPage + (delta > 0 ? -1 : 1));
            return 0;
          }
        }
        auto applyWheelZoom = [&]() {
          const float curScale = currentPreviewScale(g->layout.previewCanvas);
          const float fitScale = computePreviewFitScale(g->layout.previewCanvas);
          const float factor = (delta > 0) ? 1.15f : (1.0f / 1.15f);
          const float targetScale = curScale * factor;
          // Magnetic snap to Fit when zooming out across/near the fit threshold.
          if (delta < 0 && !g->previewFitMode && curScale > fitScale * 1.005f &&
              targetScale <= fitScale * 1.06f) {
            onCommand(kCtrlZoomFit);
          } else {
            zoomPreviewAt(targetScale, dp.x, dp.y);
          }
          InvalidateRect(hwnd, nullptr, FALSE);
        };
        if (g->previewWheelMode == kPreviewWheelDocument) {
          // Document model (default): Ctrl+Wheel always zooms; plain wheel always scrolls vertically.
          if (ctrlDown) {
            applyWheelZoom();
          } else {
            g->previewPanY += (delta > 0 ? 1.0f : -1.0f) * 110.0f;
            clampPreviewPan();
            InvalidateRect(hwnd, nullptr, FALSE);
          }
        } else {
          // Canvas model: plain wheel (or Ctrl+Wheel) always zooms at cursor; Alt+Wheel scrolls vertically.
          if (altDown) {
            g->previewPanY += (delta > 0 ? 1.0f : -1.0f) * 110.0f;
            clampPreviewPan();
            InvalidateRect(hwnd, nullptr, FALSE);
          } else {
            applyWheelZoom();
          }
        }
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
      if (g->cellEditing) {
        wchar_t ch = (wchar_t)wParam;
        if (ch >= 0x20 && ch != 0x7F) {
          g->imeCompStr.clear();
          pushCellTextUndo();
          cellEditReplaceSelection(std::wstring(1, ch));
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
      if (!g->busy && !g->grid.empty() && !g->closeDialogOpen && !g->updateDialogOpen &&
          !g->offlineDialogOpen && !g->settingsOpen && g->openCombo < 0 &&
          g->selRow >= 0 && g->selCol >= 0) {
        bool ctrlDown = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        bool altDown = (GetKeyState(VK_MENU) & 0x8000) != 0;
        wchar_t ch = (wchar_t)wParam;
        if (!ctrlDown && !altDown && ch >= 0x20 && ch != 0x7F) {
          beginCellEdit(g->selRow, g->selCol, /*clearFirst=*/true, /*inFormulaBar=*/false, 0);
          cellEditReplaceSelection(std::wstring(1, ch));
          return 0;
        }
      }
      break;
    }

    case WM_IME_STARTCOMPOSITION: {
      if (!g->inputModal.open && !g->closeDialogOpen && !g->updateDialogOpen &&
          !g->offlineDialogOpen && !g->settingsOpen && g->focusEdit < 0 &&
          !g->busy && !g->grid.empty() && g->selRow >= 0 && g->selCol >= 0) {
        if (!g->cellEditing) {
          beginCellEdit(g->selRow, g->selCol, /*clearFirst=*/true, /*inFormulaBar=*/false, 0);
        } else if (cellEditHasSelection()) {
          pushCellTextUndo();
          cellEditDeleteSelected();
        }
        updateImeWindowPosition();
      }
      break;
    }

    case WM_IME_COMPOSITION: {
      if (g->cellEditing) {
        HIMC himc = ImmGetContext(hwnd);
        if (himc) {
          if (lParam & GCS_COMPSTR) {
            LONG bytes = ImmGetCompositionStringW(himc, GCS_COMPSTR, nullptr, 0);
            if (bytes > 0) {
              std::wstring comp((size_t)(bytes / (LONG)sizeof(wchar_t)), L'\0');
              ImmGetCompositionStringW(himc, GCS_COMPSTR, &comp[0], (DWORD)bytes);
              g->imeCompStr = std::move(comp);
            } else {
              g->imeCompStr.clear();
            }
          }
          if (lParam & GCS_RESULTSTR) {
            g->imeCompStr.clear();
          }
          ImmReleaseContext(hwnd, himc);
        }
        updateImeWindowPosition();
        InvalidateRect(hwnd, nullptr, FALSE);
      }
      break;
    }

    case WM_IME_ENDCOMPOSITION: {
      if (g->cellEditing && !g->imeCompStr.empty()) {
        g->imeCompStr.clear();
        InvalidateRect(hwnd, nullptr, FALSE);
      }
      break;
    }

    case WM_KILLFOCUS:
      if (g->cellEditing) {
        commitCellEdit();
      }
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
      if (wParam == VK_SPACE && g->spacePanActive) {
        g->spacePanActive = false;
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
      }
      if (wParam == VK_OEM_5 && g->editCompareHolding) {
        g->editCompareHolding = false;
        InvalidateRect(hwnd, nullptr, FALSE);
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
      if (g->offlineDialogOpen) {
        if (wParam == VK_ESCAPE) {
          closeOfflineDialog();
        } else if (wParam == VK_RETURN) {
          if (g->offlinePhase == OfflineDialogPhase::Config) {
            if (hasOfflineModelsSelected()) startOfflineBuild();
          } else if (g->offlinePhase == OfflineDialogPhase::Done) {
            revealOfflineOutput();
          } else if (g->offlinePhase == OfflineDialogPhase::Error) {
            g->offlinePhase = OfflineDialogPhase::Config;
            refreshOfflinePlans();
            layoutModals();
            InvalidateRect(hwnd, nullptr, FALSE);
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
      bool shiftDown = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
      bool altDown = (GetKeyState(VK_MENU) & 0x8000) != 0;
      if (g->cellEditing) {
        UINT evk = resolveVirtualKey(wParam, lParam);
        if (evk == VK_ESCAPE) {
          cancelCellEdit();
          return 0;
        }
        if (evk == VK_RETURN) {
          if (altDown) {
            // Excel Alt+Enter: insert newline inside the cell
            pushCellTextUndo();
            cellEditReplaceSelection(L"\n");
            return 0;
          }
          commitCellEdit();
          moveSelectionBy(shiftDown ? -1 : 1, 0, false);
          return 0;
        }
        if (evk == VK_TAB) {
          commitCellEdit();
          moveSelectionBy(0, shiftDown ? -1 : 1, false);
          return 0;
        }
        if (msg == WM_SYSKEYDOWN) return 0;
        if (evk == VK_BACK) {
          if (cellEditHasSelection()) {
            pushCellTextUndo();
            cellEditDeleteSelected();
          } else if (g->editCaret > 0) {
            pushCellTextUndo();
            g->editText.erase((size_t)(g->editCaret - 1), 1);
            g->editCaret--;
            g->editSelAnchor = g->editCaret;
          }
          g->caretPhase = true;
          updateImeWindowPosition();
          InvalidateRect(hwnd, nullptr, FALSE);
          return 0;
        }
        if (evk == VK_DELETE) {
          if (cellEditHasSelection()) {
            pushCellTextUndo();
            cellEditDeleteSelected();
          } else if (g->editCaret < (int)g->editText.size()) {
            pushCellTextUndo();
            g->editText.erase((size_t)g->editCaret, 1);
          }
          g->caretPhase = true;
          updateImeWindowPosition();
          InvalidateRect(hwnd, nullptr, FALSE);
          return 0;
        }
        if (evk == VK_LEFT) {
          if (!shiftDown && cellEditHasSelection()) {
            cellEditMoveCaret(std::min(g->editSelAnchor, g->editCaret), false);
          } else {
            cellEditMoveCaret(g->editCaret - 1, shiftDown);
          }
          return 0;
        }
        if (evk == VK_RIGHT) {
          if (!shiftDown && cellEditHasSelection()) {
            cellEditMoveCaret(std::max(g->editSelAnchor, g->editCaret), false);
          } else {
            cellEditMoveCaret(g->editCaret + 1, shiftDown);
          }
          return 0;
        }
        if (evk == VK_HOME) {
          cellEditMoveCaret(0, shiftDown);
          return 0;
        }
        if (evk == VK_END) {
          cellEditMoveCaret((int)g->editText.size(), shiftDown);
          return 0;
        }
        if (evk == VK_UP || evk == VK_DOWN) {
          if (g->editText.find(L'\n') == std::wstring::npos) {
            commitCellEdit();
            moveSelectionBy(evk == VK_DOWN ? 1 : -1, 0, false);
          } else {
            cellEditMoveCaret(evk == VK_UP ? 0 : (int)g->editText.size(), shiftDown);
          }
          return 0;
        }
        if (ctrlDown && evk == 'Z' && !shiftDown) {
          undoCellTextEdit();
          return 0;
        }
        if (ctrlDown && ((evk == 'Y' && !shiftDown) || (evk == 'Z' && shiftDown))) {
          redoCellTextEdit();
          return 0;
        }
        if (ctrlDown && evk == 'A') {
          g->editSelAnchor = 0;
          g->editCaret = (int)g->editText.size();
          g->caretPhase = true;
          InvalidateRect(hwnd, nullptr, FALSE);
          return 0;
        }
        if (ctrlDown && evk == 'C') {
          std::wstring txt = cellEditHasSelection() ? cellEditSelectedText() : g->editText;
          if (!txt.empty()) copyTextToClipboard(txt);
          return 0;
        }
        if (ctrlDown && evk == 'X') {
          std::wstring txt = cellEditHasSelection() ? cellEditSelectedText() : g->editText;
          if (!txt.empty()) copyTextToClipboard(txt);
          if (cellEditHasSelection() || !g->editText.empty()) {
            pushCellTextUndo();
          }
          if (cellEditHasSelection()) {
            cellEditDeleteSelected();
          } else {
            g->editText.clear();
            g->editCaret = g->editSelAnchor = 0;
          }
          g->caretPhase = true;
          InvalidateRect(hwnd, nullptr, FALSE);
          return 0;
        }
        if (ctrlDown && evk == 'V') {
          std::wstring clip = readClipboardUnicodeText();
          if (!clip.empty()) {
            std::wstring cleaned;
            cleaned.reserve(clip.size());
            for (wchar_t ch : clip) {
              if (ch != L'\r') cleaned.push_back(ch);
            }
            pushCellTextUndo();
            cellEditReplaceSelection(cleaned);
          }
          return 0;
        }
        return 0;
      }
      if (msg != WM_SYSKEYDOWN && g->focusEdit < 0 && ctrlDown && !g->busy) {
        UINT zvk = resolveVirtualKey(wParam, lParam);
        if (zvk == 'Z' && shiftDown && !g->editBarOpen && !g->tableRedoStack.empty()) {
          redoTableEdit();
          return 0;
        }
        if (zvk == 'Y' && !shiftDown && !g->editBarOpen && !g->tableRedoStack.empty()) {
          redoTableEdit();
          return 0;
        }
        if (zvk == 'Z' && !shiftDown && !g->editBarOpen && !g->tableUndoStack.empty()) {
          undoTableEdit();
          return 0;
        }
      }
      if (msg != WM_SYSKEYDOWN && g->focusEdit < 0 && ctrlDown && wParam == 'Z' && !g->busy &&
          g->layoutBarOpen && !g->layoutUndoStack.empty()) {
        undoLayoutEdit();
        return 0;
      }
      if (msg != WM_SYSKEYDOWN && g->focusEdit < 0 && ctrlDown && wParam == 'Z' && !g->busy &&
          !g->editUndoStack.empty()) {
        undoImageEdit();
        return 0;
      }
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
        } else if (g->docxConverting) {
          cancelDocxConversion();
        } else if (g->layoutBarOpen) {
          if (g->selectedLayoutBox >= 0) {
            g->selectedLayoutBox = -1;
            syncControlStates();
            InvalidateRect(hwnd, nullptr, FALSE);
          } else {
            onCommand(kCtrlLayoutToggle);
          }
        } else if (g->selRow >= 0) {
          g->selRow = g->selCol = -1;
          g->selEndRow = g->selEndCol = -1;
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
      if (g->layoutBarOpen && !g->busy && g->previewBmp && mods == 0) {
        if (vk == VK_SPACE) {
          if (!g->spacePanActive) {
            g->spacePanActive = true;
            InvalidateRect(hwnd, nullptr, FALSE);
          }
          return 0;
        }
        if (vk == VK_DELETE || vk == VK_BACK) {
          deleteSelectedLayoutBox();
          return 0;
        }
        if (vk >= '1' && vk <= '7') {
          onCommand(kCtrlLayoutKindBase + (int)(vk - '1'));
          return 0;
        }
      }
      if (g->editBarOpen && !g->busy && g->previewBmp && mods == 0) {
        if (vk == VK_SPACE) {
          if (!g->spacePanActive) {
            g->spacePanActive = true;
            InvalidateRect(hwnd, nullptr, FALSE);
          }
          return 0;
        }
        if (vk == VK_OEM_5 && g->imageCleanup.isActive()) {
          if (!g->editCompareHolding) {
            g->editCompareHolding = true;
            InvalidateRect(hwnd, nullptr, FALSE);
          }
          return 0;
        }
        if (g->editTool == AppState::EditTool::Crop) {
          if (vk == VK_RETURN) {
            applyCropMode();
            return 0;
          }
          if (vk == VK_ESCAPE) {
            cancelCropMode();
            return 0;
          }
        }
        if (vk >= '1' && vk <= '4') {
          static constexpr int kToolCmds[4] = {kCtrlEditModeSmart, kCtrlEditModePickWm,
                                               kCtrlEditModeErase, kCtrlEditModeCrop};
          onCommand(kToolCmds[vk - '1']);
          return 0;
        }
        if ((vk == VK_OEM_4 || vk == VK_OEM_6) && isEditBrushTool()) {
          if (g->editTool == AppState::EditTool::PickWatermark) {
            g->imageCleanup.tolerance =
                std::clamp(g->imageCleanup.tolerance + (vk == VK_OEM_6 ? 4.0f : -4.0f), 10.0f,
                           80.0f);
            if (g->imageCleanup.autoWatermark || !g->imageCleanup.watermarkSamples.empty()) {
              rebuildEditedPreviewBitmap();
            }
          } else {
            g->editBrushRadiusNorm =
                std::clamp(g->editBrushRadiusNorm + (vk == VK_OEM_6 ? 0.005f : -0.005f), 0.008f,
                           0.072f);
          }
          saveHotkeySettings();
          InvalidateRect(hwnd, nullptr, FALSE);
          return 0;
        }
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
        if (!g->busy) {
          // When a table cell is selected and clipboard holds text (not an image/file),
          // paste directly into the table like Excel; otherwise paste image for recognition.
          bool hasImgClip = IsClipboardFormatAvailable(CF_BITMAP) ||
                            IsClipboardFormatAvailable(CF_DIB) ||
                            IsClipboardFormatAvailable(CF_HDROP);
          if (!g->grid.empty() && g->selRow >= 0 && g->selCol >= 0 && !hasImgClip &&
              IsClipboardFormatAvailable(CF_UNICODETEXT)) {
            pasteClipboardToGrid();
          } else {
            pasteImageFromClipboard();
          }
        }
        return 0;
      }
      if (g->shortcuts[kScExportXlsx].matches(mods, vk)) {
        if (!g->busy && !g->grid.empty()) exportXlsxDialog();
        return 0;
      }
      if (g->shortcuts[kScCopyResult].matches(mods, vk)) {
        if (!g->grid.empty()) {
          copySelectionToClipboard();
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
        if (mods == MOD_CONTROL && vk == 'A') {
          g->selRow = 0;
          g->selCol = 0;
          g->selEndRow = (int)g->grid.size() - 1;
          g->selEndCol = (int)g->colWidths.size() - 1;
          InvalidateRect(hwnd, nullptr, FALSE);
          return 0;
        }
        if (mods == MOD_CONTROL && vk == 'X' && g->selRow >= 0 && g->selCol >= 0) {
          cutSelectionToClipboard();
          return 0;
        }
        if (mods == 0 && vk == VK_F2 && g->selRow >= 0 && g->selCol >= 0) {
          editTableCell(g->selRow, g->selCol);
          return 0;
        }
        if ((mods == 0 || mods == MOD_SHIFT) && vk == VK_F8) {
          jumpToNextSuspiciousCell(mods == MOD_SHIFT);
          return 0;
        }
        if (mods == (MOD_CONTROL | MOD_SHIFT) && vk == VK_SPACE) {
          verifySelectedCells();
          return 0;
        }
        if ((mods == 0 || mods == MOD_SHIFT) && vk == VK_RETURN && g->selRow >= 0 && g->selCol >= 0) {
          moveSelectionBy(mods == MOD_SHIFT ? -1 : 1, 0, false);
          return 0;
        }
        if ((mods == 0 || mods == MOD_SHIFT) && vk == VK_TAB) {
          moveSelectionBy(0, mods == MOD_SHIFT ? -1 : 1, false);
          return 0;
        }
        if (mods == 0 && vk == VK_DELETE && g->selRow >= 0 && g->selCol >= 0) {
          clearSelectedCells();
          return 0;
        }
        if (mods == 0 && vk == VK_BACK && g->selRow >= 0 && g->selCol >= 0) {
          beginCellEdit(g->selRow, g->selCol, /*clearFirst=*/true, /*inFormulaBar=*/false, 0);
          return 0;
        }
        if (vk == VK_HOME && g->selRow >= 0) {
          if (mods == MOD_CONTROL) {
            g->selRow = g->selEndRow = 0;
            g->selCol = g->selEndCol = 0;
          } else if (mods == 0) {
            g->selCol = g->selEndCol = 0;
            g->selEndRow = g->selRow;
          }
          ensureCellVisible(g->selRow, g->selCol);
          InvalidateRect(hwnd, nullptr, FALSE);
          return 0;
        }
        if (vk == VK_END && g->selRow >= 0) {
          if (mods == MOD_CONTROL) {
            g->selRow = g->selEndRow = (int)g->grid.size() - 1;
            g->selCol = g->selEndCol = (int)g->colWidths.size() - 1;
          } else if (mods == 0) {
            g->selCol = g->selEndCol = (int)g->colWidths.size() - 1;
            g->selEndRow = g->selRow;
          }
          ensureCellVisible(g->selRow, g->selCol);
          InvalidateRect(hwnd, nullptr, FALSE);
          return 0;
        }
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
        if ((mods == 0 || mods == MOD_SHIFT) &&
            (vk == VK_UP || vk == VK_DOWN || vk == VK_LEFT || vk == VK_RIGHT)) {
          const int dr = (vk == VK_DOWN) ? 1 : (vk == VK_UP ? -1 : 0);
          const int dc = (vk == VK_RIGHT) ? 1 : (vk == VK_LEFT ? -1 : 0);
          moveSelectionBy(dr, dc, mods == MOD_SHIFT);
          return 0;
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
      if (g->offlineDialogOpen) {
        POINT pt{};
        GetCursorPos(&pt);
        ScreenToClient(hwnd, &pt);
        D2D1_POINT_2F dp = clientPxToDip(pt);
        SetCursor(hitOfflineDialogElement(dp.x, dp.y) != kOffHitNone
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
        if (!g->busy && !g->grid.empty()) {
          int rIdx = -1;
          if (g->gridDrag == AppState::GridDragMode::ResizeCol ||
              hitTableColResizeBorder(dp.x, dp.y, rIdx)) {
            SetCursor(LoadCursorW(nullptr, IDC_SIZEWE));
            return TRUE;
          }
          if (g->gridDrag == AppState::GridDragMode::ResizeRow ||
              hitTableRowResizeBorder(dp.x, dp.y, rIdx)) {
            SetCursor(LoadCursorW(nullptr, IDC_SIZENS));
            return TRUE;
          }
          if (g->gridDrag == AppState::GridDragMode::FillHandle ||
              hitTableFillHandle(dp.x, dp.y)) {
            SetCursor(LoadCursorW(nullptr, IDC_CROSS));
            return TRUE;
          }
          if (ptInRect(g->layout.tableFormulaInput, dp.x, dp.y) ||
              (g->cellEditing && !g->cellEditInFormulaBar &&
               ptInRect(g->activeCellEditorRect, dp.x, dp.y))) {
            SetCursor(LoadCursorW(nullptr, IDC_IBEAM));
            return TRUE;
          }
        }
        if (g->panningPreview || (g->editBarOpen && g->spacePanActive &&
                                  ptInRect(g->layout.previewCanvas, dp.x, dp.y))) {
          SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
          return TRUE;
        }
        if (g->compareSplitDragging) {
          SetCursor(LoadCursorW(nullptr, IDC_SIZEWE));
          return TRUE;
        }
        if (g->previewBmp &&
            (g->previewVThumbDown || g->previewVThumbHot ||
             ptInRect(g->layout.previewComparePill, dp.x, dp.y) ||
             ptInRect(g->layout.previewSmartApplyBtn, dp.x, dp.y) ||
             ptInRect(g->layout.previewSmartCloseBtn, dp.x, dp.y) ||
             (g->editBarOpen &&
              (g->editSliderDragging || ptInRect(g->layout.previewEditSlider, dp.x, dp.y))))) {
          SetCursor(LoadCursorW(nullptr, IDC_HAND));
          return TRUE;
        }
        if (g->compareSplitMode && !g->editCompareHolding &&
            g->editTool != AppState::EditTool::Crop && g->imageCleanup.isActive()) {
          const D2D1_RECT_F dst = previewImageDestRect();
          const float splitX =
              dst.left + std::clamp(g->compareSplitX, 0.05f, 0.95f) * (dst.right - dst.left);
          if (std::fabs(dp.x - splitX) <= 16.0f && dp.y >= dst.top && dp.y <= dst.bottom) {
            SetCursor(LoadCursorW(nullptr, IDC_SIZEWE));
            return TRUE;
          }
        }
        if (g->layoutBarOpen && g->previewBmp && !g->spacePanActive &&
            ptInRect(g->layout.previewCanvas, dp.x, dp.y) &&
            !ptInRect(g->layout.previewZoomDock, dp.x, dp.y) &&
            !ptInRect(g->layout.previewPageDock, dp.x, dp.y)) {
          AppState::CropDragMode m = g->layoutDragMode;
          if (!g->layoutDragging) (void)hitLayoutBoxHandle(dp, &m);
          LPCWSTR cur = IDC_CROSS;
          switch (m) {
            case AppState::CropDragMode::TL:
            case AppState::CropDragMode::BR: cur = IDC_SIZENWSE; break;
            case AppState::CropDragMode::TR:
            case AppState::CropDragMode::BL: cur = IDC_SIZENESW; break;
            case AppState::CropDragMode::Left:
            case AppState::CropDragMode::Right: cur = IDC_SIZEWE; break;
            case AppState::CropDragMode::Top:
            case AppState::CropDragMode::Bottom: cur = IDC_SIZENS; break;
            case AppState::CropDragMode::Move: cur = IDC_SIZEALL; break;
            default: cur = IDC_CROSS; break;
          }
          SetCursor(LoadCursorW(nullptr, cur));
          return TRUE;
        }
        if (g->editBarOpen && g->previewBmp && g->editTool == AppState::EditTool::Crop &&
            ptInRect(g->layout.previewCanvas, dp.x, dp.y) &&
            !ptInRect(g->layout.previewZoomDock, dp.x, dp.y) &&
            !ptInRect(g->layout.previewPageDock, dp.x, dp.y)) {
          AppState::CropDragMode m = g->editingCrop ? g->cropDragMode : hitCropHandle(dp);
          LPCWSTR cur = IDC_CROSS;
          switch (m) {
            case AppState::CropDragMode::TL:
            case AppState::CropDragMode::BR: cur = IDC_SIZENWSE; break;
            case AppState::CropDragMode::TR:
            case AppState::CropDragMode::BL: cur = IDC_SIZENESW; break;
            case AppState::CropDragMode::Left:
            case AppState::CropDragMode::Right: cur = IDC_SIZEWE; break;
            case AppState::CropDragMode::Top:
            case AppState::CropDragMode::Bottom: cur = IDC_SIZENS; break;
            case AppState::CropDragMode::Move: cur = IDC_SIZEALL; break;
            default: cur = IDC_CROSS; break;
          }
          SetCursor(LoadCursorW(nullptr, cur));
          return TRUE;
        }
        if (g->editBarOpen && g->previewBmp && g->editTool != AppState::EditTool::Pan &&
            ptInRect(g->layout.previewCanvas, dp.x, dp.y) &&
            !ptInRect(g->layout.previewZoomDock, dp.x, dp.y) &&
            !ptInRect(g->layout.previewPageDock, dp.x, dp.y)) {
          SetCursor(LoadCursorW(nullptr, IDC_CROSS));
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
        if (res->ok && !res->bgr.empty()) {
          ID2D1Bitmap* newBmp = nullptr;
          if (createD2DBitmapFromBgr(res->bgr, &newBmp) && newBmp) {
            const UINT w = (UINT)res->bgr.cols;
            const UINT h = (UINT)res->bgr.rows;
            storePdfPageInCache(res->pageIndex, newBmp, w, h);
            release(g->previewBmp);
            g->previewBmp = newBmp;
            g->imgPixelW = w;
            g->imgPixelH = h;
            g->previewCleanupCache.clear();
            if (g->imageCleanup.applyToAllPdfPages && g->imageCleanup.isActive()) {
              g->previewRawBgr = std::move(res->bgr);
              rebuildEditedPreviewBitmap();
            } else if (g->editBarOpen) {
              g->previewRawBgr = std::move(res->bgr);
              release(g->previewEditedBmp);
              release(g->previewOrigWorkBmp);
              requestAsyncPreviewCleanup(/*detectOnly=*/true);
            } else {
              g->previewRawBgr.release();
              release(g->previewEditedBmp);
              release(g->previewOrigWorkBmp);
            }
          } else {
            setInfoBar(InfoSeverity::Error,
                       L"PDF 第 " + std::to_wstring(res->pageIndex + 1) + L" 页预览位图创建失败");
          }
        } else if (!res->cancelled) {
          setInfoBar(InfoSeverity::Error,
                     L"PDF 第 " + std::to_wstring(res->pageIndex + 1) + L" 页渲染失败：" +
                         (res->err.empty() ? L"未知错误" : res->err));
        }
        layoutUI();
        resetPreviewViewForCurrentImage();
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
        if (returnToTray || !isAppInForeground()) {
          showTrayBalloon(L"写入 WPS 失败", res->error, NIIF_ERROR);
        }
      }
      InvalidateRect(g->hwnd, nullptr, FALSE);
      return 0;
    }

    case WM_APP_DOCX_PROGRESS: {
      std::unique_ptr<std::wstring> progMsg(reinterpret_cast<std::wstring*>(lParam));
      if (progMsg && g->docxConverting && !g->docxCancel.load()) {
        setInfoBar(InfoSeverity::Info, *progMsg);
        InvalidateRect(g->hwnd, nullptr, FALSE);
      }
      return 0;
    }

    case WM_APP_DOCX_DONE: {
      std::unique_ptr<DocxConvertAsyncResult> res(
          reinterpret_cast<DocxConvertAsyncResult*>(lParam));
      if (g->docxWorker.joinable()) g->docxWorker.join();
      g->docxConverting = false;
      syncControlStates();
      if (!res) return 0;
      if (res->ok) {
        std::wstring doneMsg = L"已转换并导出 Word 文档：";
        doneMsg += std::to_wstring(res->stats.headings) + L" 个标题、";
        doneMsg += std::to_wstring(res->stats.paragraphs) + L" 段正文、";
        doneMsg += std::to_wstring(res->stats.tables) + L" 个表格、";
        doneMsg += std::to_wstring(res->stats.editableCharts) + L" 个可编辑图表、";
        if (res->stats.formulas > 0) {
          doneMsg += std::to_wstring(res->stats.formulas) + L" 个原生公式、";
        }
        doneMsg += std::to_wstring(res->stats.images) + L" 张插图。";
        setInfoBar(InfoSeverity::Success, doneMsg);
      } else {
        setInfoBar(InfoSeverity::Error, L"转换 Word 失败：" + res->error);
      }
      InvalidateRect(g->hwnd, nullptr, FALSE);
      return 0;
    }

    case WM_APP_LAYOUT_DONE: {
      std::unique_ptr<AppState::LayoutDetectAsyncResult> res(
          reinterpret_cast<AppState::LayoutDetectAsyncResult*>(lParam));
      if (g->layoutWorker.joinable()) g->layoutWorker.join();
      g->layoutDetecting = false;
      if (res && res->ok) {
        pushLayoutUndo();
        g->docLayoutBoxes.erase(
            std::remove_if(g->docLayoutBoxes.begin(), g->docLayoutBoxes.end(),
                           [pg = res->pageIndex](const tr::DocLayoutBox& b) {
                             return b.pageIndex == pg;
                           }),
            g->docLayoutBoxes.end());
        for (auto& b : res->boxes) g->docLayoutBoxes.push_back(std::move(b));
        g->selectedLayoutBox = -1;
        setInfoBar(InfoSeverity::Success,
                   L"已检测到 " + std::to_wstring(res->boxes.size()) +
                       L" 个版面区域，可拖拽调整、右键切换类别或增删框后直接转 Word。");
      } else if (res && !res->error.empty()) {
        setInfoBar(InfoSeverity::Warning, L"自动版面检测未完成：" + res->error);
      }
      syncControlStates();
      InvalidateRect(g->hwnd, nullptr, FALSE);
      return 0;
    }

    case WM_APP_CLEANUP_DONE: {
      std::unique_ptr<AppState::CleanupAsyncResult> res(
          reinterpret_cast<AppState::CleanupAsyncResult*>(lParam));
      if (!res) return 0;
      uint64_t curGen = 0;
      {
        std::lock_guard<std::mutex> lk(g->cleanupMtx);
        curGen = g->cleanupJobGen;
      }
      if (res->gen != curGen || g->previewRawBgr.empty()) return 0;
      if (res->cacheOk) {
        g->previewCleanupCache = res->cacheSnapshot;
        if (res->ranAutoDetect) {
          g->smartHint = res->smartHint;
          if (!g->imageCleanup.isActive() && g->smartHint.any() &&
              g->smartBannerKind == AppState::SmartBannerKind::None) {
            g->smartBannerKind = AppState::SmartBannerKind::AutoDetected;
            g->smartBannerText = L"检测到" + g->smartHint.summaryZh;
          }
        }
        if (!res->detectOnly && g->dc) {
          if (!res->cleanedBgr.empty()) {
            createD2DBitmapFromBgr(res->cleanedBgr, &g->previewEditedBmp);
          }
          if (!res->origWorkBgr.empty() &&
              (res->origWorkKey != g->origWorkBmpKey || !g->previewOrigWorkBmp)) {
            createD2DBitmapFromBgr(res->origWorkBgr, &g->previewOrigWorkBmp);
            g->origWorkBmpKey = res->origWorkKey;
          }
          if (res->resetViewAfter) {
            resetPreviewViewForCurrentImage();
          } else {
            clampPreviewPan();
          }
        }
        syncControlStates();
        layoutUI();
        InvalidateRect(hwnd, nullptr, FALSE);
      }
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
      updateTaskbarAndTitleProgress();
      ensureAnimTimer();
      InvalidateRect(hwnd, nullptr, FALSE);
      return 0;
    }

    case WM_APP_DONE: {
      auto* payload = reinterpret_cast<std::vector<tr::TableResult>*>(lParam);
      const uint64_t doneGen = static_cast<uint64_t>(wParam);
      // SAVE-01: Reject stale late worker completions from an older task/document generation!
      if (doneGen != 0 && doneGen != g->activeTaskGen) {
        delete payload;
        return 0;
      }
      // SAVE-01: If user had unsaved edits before re-recognizing, confirm replacing them with new candidate.
      if (g->hasPendingRetryBackup && hasUnsavedTableEdits() && g->autoExportPath.empty() &&
          !g->autoCopyAndExit) {
        const size_t newTables = payload ? payload->size() : 0;
        const std::wstring replaceMsg =
            L"重新识别已完成（新候选共 " + std::to_wstring(newTables) +
            L" 张表），是否用新识别结果替换您此前已修改的表格？\n\n"
            L"· 点击「是」：采用新识别结果\n"
            L"· 点击「否」：保留您原有的修改结果";
        if (MessageBoxW(hwnd, replaceMsg.c_str(), L"确认替换已有修改", MB_YESNO | MB_ICONQUESTION) != IDYES) {
          delete payload;
          g->hasPendingRetryBackup = false;
          g->retryBackupTables.clear();
          g->retryBackupMetas.clear();
          g->progressPhase = ProgressPhase::None;
          g->busy = false;
          if (g->worker.joinable()) g->worker.join();
          updateTaskbarAndTitleProgress();
          syncControlStates();
          layoutUI();
          setInfoBar(InfoSeverity::Info, L"已保留原有编辑结果，未采用本次重新识别输出。");
          InvalidateRect(hwnd, nullptr, FALSE);
          return 0;
        }
      }
      g->hasPendingRetryBackup = false;
      g->retryBackupTables.clear();
      g->retryBackupMetas.clear();

      g->tables = std::move(*payload);
      delete payload;
      g->tableMetas.clear();
      g->tableMetas.resize(g->tables.size());
      g->tableHistories.clear();
      g->tableHistories.resize(g->tables.size());
      for (size_t i = 0; i < g->tables.size(); ++i) {
        const tr::TableResult& tbl = g->tables[i];
        tr::workspace::TableState initTs;
        initTs.grid = tbl.grid;
        initTs.spans = tbl.spans;
        initTs.initMetaFromRecognition(tbl.cellConf, tbl.cellBoxes, 0, static_cast<int>(i));
        g->tableMetas[i] = initTs.meta;

        AppState::TableEditHistory& hist = g->tableHistories[i];
        hist.original.grid = tbl.grid;
        hist.original.spans = tbl.spans;
        hist.original.meta = initTs.meta;
        hist.original.rawColPx.reserve(tbl.colPx.size());
        for (double v : tbl.colPx) hist.original.rawColPx.push_back((float)v);
        hist.original.rawRowPx.reserve(tbl.rowPx.size());
        for (double v : tbl.rowPx) hist.original.rawRowPx.push_back((float)v);
        if (!tbl.grid.empty()) {
          hist.original.selRow = 0;
          hist.original.selEndRow = 0;
          int cols = tr::table_edit::gridCols(tbl.grid);
          hist.original.selCol = cols > 0 ? 0 : -1;
          hist.original.selEndCol = hist.original.selCol;
        }
        hist.hasOriginal = true;
      }
      g->tableUndoStack.clear();
      g->tableRedoStack.clear();
      g->currentWorkspaceRev = 1;
      g->savedWorkspaceRev = 1;
      g->activeTable = -1;
      if (!g->tables.empty()) {
        activateTable(0);
      } else {
        g->activeTable = 0;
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
      g->taskbarErrorState = false;
      updateTaskbarAndTitleProgress();
      applyModelCachePolicyAfterRun();
      syncControlStates();
      layoutUI();
      // Front-end (in-window) runs and background hotkey/tray runs have independent
      // auto-copy switches; a run is "background" exactly when it will pop the export chooser.
      const bool backgroundRun = g->showExportDialogAfterRun;
      const bool autoCopyEnabled =
          backgroundRun ? (g->backgroundAction == kBgActionCopyTsv) : g->autoCopyTsv;
      const bool autoWpsEnabled = backgroundRun && (g->backgroundAction == kBgActionSendToWps);
      bool autoCopied = false;
      if (g->grid.empty()) {
        setInfoBar(InfoSeverity::Warning, L"识别完成，但未识别出表格内容。");
      } else {
        std::wstring modeTag;
        if (!g->tables.empty()) {
          std::wstring eng = utf8ToWide(g->tables[0].engineUsed);
          std::wstring pre = utf8ToWide(g->tables[0].preprocessMode);
          if (!eng.empty() && !pre.empty()) {
            modeTag = L"（" + eng + L" · " + pre + L"）";
          } else if (!eng.empty()) {
            modeTag = L"（" + eng + L"）";
          } else if (!pre.empty()) {
            modeTag = L"（" + pre + L"）";
          }
        }
        if ((autoCopyEnabled && g->autoExportPath.empty()) || g->autoCopyAndExit) {
          autoCopied = copyTableAsTsv();
          if (autoCopied) {
            std::wstring doneMsg = L"识别完成" + modeTag + L"，共 " +
                                   std::to_wstring(g->tables.size()) + L" 张表；当前 " +
                                   std::to_wstring(g->grid.size()) + L" 行 × " +
                                   std::to_wstring(g->colWidths.size()) +
                                   L" 列，已自动复制，可直接 Ctrl+V 粘贴到 Excel / WPS。";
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
          writeAllTablesXlsx(g->autoExportPath, false);
          DestroyWindow(hwnd);
        } catch (const std::exception& e) {
          setInfoBar(InfoSeverity::Error, L"自动导出失败：" + utf8ToWide(e.what()));
        }
      } else if (g->autoCopyAndExit) {
        DestroyWindow(hwnd);
        return 0;
      }
      // Global-hotkey flow: surface the export chooser as its own standalone window so it
      // never brings the main window along with it; when auto-copy TSV or auto-WPS is enabled,
      // stay in the background and report via tray notification + floating HUD.
      if (g->showExportDialogAfterRun) {
        const bool fromTray = g->hotkeyTriggeredFromTray;
        g->showExportDialogAfterRun = false;
        g->hotkeyTriggeredFromTray = false;
        if (g->grid.empty()) {
          showTrayBalloon(L"未识别出表格", L"识别已完成，但未检测到有效表格内容。", NIIF_WARNING);
          showStatusHud(L"未识别出表格", L"识别已完成，但未检测到有效表格内容。", true, 3000);
        } else if (autoCopyEnabled) {
          if (autoCopied) {
            const std::wstring hudMsg = L"识别完成（" + std::to_wstring(g->grid.size()) + L" 行 × " +
                                        std::to_wstring(g->colWidths.size()) +
                                        L" 列），可直接 Ctrl+V 粘贴到 Excel / WPS。";
            showTrayBalloon(L"表格已自动复制", hudMsg);
            showStatusHud(L"表格已自动复制", hudMsg, false, 2800);
          } else {
            showTrayBalloon(L"自动复制失败", L"识别完成，但无法访问剪贴板。", NIIF_ERROR);
            showStatusHud(L"自动复制失败", L"识别完成，但无法访问剪贴板。", true, 3200);
          }
        } else if (autoWpsEnabled) {
          const std::wstring hudMsg = L"识别完成（" + std::to_wstring(g->grid.size()) + L" 行 × " +
                                      std::to_wstring(g->colWidths.size()) + L" 列），正在写入 WPS…";
          showStatusHud(L"正在写入 WPS", hudMsg, false, 2500);
          beginSendTableToWps(fromTray);
        } else {
          hideStatusHud();
          openResultPopup(fromTray);
        }
      } else if (g->autoExportPath.empty() && !isAppInForeground()) {
        // Normal run finished while the window was hidden, minimized, or behind another app.
        if (g->grid.empty()) {
          showTrayBalloon(L"未识别出表格", L"识别已完成，但未检测到有效表格内容，点击查看详情。",
                          NIIF_WARNING);
          showStatusHud(L"未识别出表格", L"未检测到有效表格内容。", true, 3000);
        } else {
          std::wstring summary = L"共 " + std::to_wstring(g->tables.size()) + L" 张表（" +
                                 std::to_wstring(g->grid.size()) + L" 行 × " +
                                 std::to_wstring(g->colWidths.size()) + L" 列）";
          if (autoCopied) {
            showTrayBalloon(L"识别完成并已复制",
                            summary + L"，可直接 Ctrl+V 粘贴到 Excel / WPS。");
            showStatusHud(L"识别完成并已复制", summary + L"，可直接粘贴。", false, 2800);
          } else {
            showTrayBalloon(L"识别完成", summary + L"，点击通知查看结果。");
            showStatusHud(L"识别完成", summary, false, 2800);
          }
        }
        if (IsWindowVisible(hwnd)) {
          FLASHWINFO fwi{sizeof(fwi), hwnd, FLASHW_TRAY | FLASHW_TIMERNOFG, 3, 0};
          FlashWindowEx(&fwi);
        }
      } else {
        hideStatusHud();
      }
      return 0;
    }

    case WM_APP_CANCELLED: {
      if (g->worker.joinable()) g->worker.join();
      if (g->hasPendingRetryBackup) {
        g->tables = std::move(g->retryBackupTables);
        g->tableMetas = std::move(g->retryBackupMetas);
        g->hasPendingRetryBackup = false;
        if (!g->tables.empty()) {
          activateTable(std::clamp(g->retryBackupActiveTable, 0, (int)g->tables.size() - 1));
        }
      }
      g->showExportDialogAfterRun = false;
      g->hotkeyTriggeredFromTray = false;
      g->busy = false;
      g->taskbarErrorState = false;
      applyModelCachePolicyAfterRun();
      g->progressPhase = ProgressPhase::None;
      g->progressPct = 0;
      g->animProgressPct = 0.0f;
      g->indeterminate = false;
      g->progressStage = L"已取消";
      updateTaskbarAndTitleProgress();
      syncControlStates();
      setInfoBar(InfoSeverity::Info, L"已取消本次识别任务（原有编辑结果已保留）。");
      return 0;
    }

    case WM_APP_UPDATE_CHECK_DONE: {
      std::unique_ptr<UpdateCheckOutcome> outcome(reinterpret_cast<UpdateCheckOutcome*>(lParam));
      g->updateChecking = false;
      const bool manual = outcome ? outcome->manual : false;
      const bool hasSoftwareUpdate = outcome ? outcome->hasSoftwareUpdate : false;
      tr::SoftwareUpdateInfo info = outcome ? outcome->softwareInfo : tr::SoftwareUpdateInfo{};
      const std::wstring checkError = outcome ? outcome->error : L"";

      if (hasSoftwareUpdate) {
        g->availableUpdate = std::move(info);
        g->updatePhase = UpdateDialogPhase::Available;
        g->updateErrorMessage.clear();
        syncControlStates();
        const std::wstring verLabel = formatVersionLabel(utf8ToWide(g->availableUpdate.version));
        setInfoBar(InfoSeverity::Info,
                   L"发现新版本 " + verLabel + L"，点击标题栏更新图标可查看并下载。");
        showTrayBalloon(L"发现新版本 " + verLabel,
                        L"点击此通知、标题栏更新按钮或托盘菜单可下载并更新。",
                        NIIF_INFO, BalloonClickAction::OpenUpdate);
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
                        L"点击此通知、标题栏更新按钮或托盘菜单可立即重启并更新。",
                        NIIF_INFO, BalloonClickAction::OpenUpdate);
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

    case WM_APP_OFFLINE_PROGRESS: {
      std::unique_ptr<OfflineProgressMsg> offMsg(reinterpret_cast<OfflineProgressMsg*>(lParam));
      if (offMsg && g->offlineRunning) {
        g->offlineProgressPct = offMsg->pct;
        if (!offMsg->stage.empty()) g->offlineProgressStage = offMsg->stage;
        ensureAnimTimer();
        InvalidateRect(hwnd, nullptr, FALSE);
      }
      return 0;
    }

    case WM_APP_OFFLINE_DONE: {
      std::unique_ptr<OfflineBuildOutcome> outcome(reinterpret_cast<OfflineBuildOutcome*>(lParam));
      if (g->offlineWorker.joinable()) g->offlineWorker.join();
      g->offlineRunning = false;
      const tr::OfflineBuildResult r = outcome ? outcome->result : tr::OfflineBuildResult{};
      if (r.ok) {
        g->offlinePhase = OfflineDialogPhase::Done;
        g->offlineProgressPct = 100;
        g->animOfflineProgressPct = 100.0f;
        g->offlineOutputPath = r.outputPath;
        g->offlineOutputBytes = r.outputBytes;
        g->offlineFileCount = r.fileCount;
        g->offlineErrorMessage.clear();
        setInfoBar(InfoSeverity::Success,
                   L"离线版制作完成（" + tr::formatOfflineBytes(r.outputBytes) + L"）：" +
                       r.outputPath);
        showTrayBalloon(L"离线版制作完成",
                        L"已保存到：" + r.outputPath, NIIF_INFO);
      } else if (r.cancelled) {
        g->offlinePhase = OfflineDialogPhase::Config;
        g->offlineProgressPct = -1;
        g->animOfflineProgressPct = 0.0f;
        g->offlineProgressStage.clear();
        refreshOfflinePlans();
        setInfoBar(InfoSeverity::Info, L"已取消制作离线版。");
      } else {
        g->offlinePhase = OfflineDialogPhase::Error;
        g->offlineErrorMessage = r.error.empty() ? L"制作离线版失败。" : r.error;
        setInfoBar(InfoSeverity::Error, L"制作离线版失败：" + g->offlineErrorMessage);
      }
      layoutModals();
      InvalidateRect(hwnd, nullptr, FALSE);
      return 0;
    }

    case WM_APP_ERROR: {
      auto* msgText = reinterpret_cast<std::string*>(lParam);
      std::wstring w = msgText ? utf8ToWide(*msgText) : L"未知错误";
      delete msgText;
      if (g->worker.joinable()) g->worker.join();
      if (g->hasPendingRetryBackup) {
        g->tables = std::move(g->retryBackupTables);
        g->tableMetas = std::move(g->retryBackupMetas);
        g->hasPendingRetryBackup = false;
        if (!g->tables.empty()) {
          activateTable(std::clamp(g->retryBackupActiveTable, 0, (int)g->tables.size() - 1));
        }
      }
      g->showExportDialogAfterRun = false;
      g->hotkeyTriggeredFromTray = false;
      g->busy = false;
      applyModelCachePolicyAfterRun();
      g->progressPhase = ProgressPhase::None;
      g->progressPct = 0;
      g->animProgressPct = 0.0f;
      g->indeterminate = false;
      g->progressStage = L"识别失败";
      const bool inBg = !isAppInForeground();
      g->taskbarErrorState = inBg;
      updateTaskbarAndTitleProgress();
      syncControlStates();
      setInfoBar(InfoSeverity::Error, L"识别失败：" + w);
      if (inBg) {
        showTrayBalloon(L"识别失败", w, NIIF_ERROR);
        showStatusHud(L"识别失败", w, true, 3500);
        if (IsWindowVisible(hwnd)) {
          FLASHWINFO fwi{sizeof(fwi), hwnd, FLASHW_TRAY | FLASHW_TIMERNOFG, 3, 0};
          FlashWindowEx(&fwi);
        }
      } else {
        hideStatusHud();
      }
      if (!g->autoExportPath.empty() || g->autoCopyAndExit) {
        DestroyWindow(hwnd);
      }
      return 0;
    }

    case WM_DESTROY:
      if (g->hudHwnd) {
        DestroyWindow(g->hudHwnd);
        g->hudHwnd = nullptr;
      }
      stopCleanupWorker();
      if (captureWindowPlacement()) saveHotkeySettings();
      if (g->taskbarList) {
        g->taskbarList->Release();
        g->taskbarList = nullptr;
      }
      removeTrayIcon();
      if (g->hotkeyRegistered) {
        UnregisterHotKey(hwnd, kHotkeyId);
        g->hotkeyRegistered = false;
      }
      KillTimer(hwnd, kAnimTimerId);
      KillTimer(hwnd, kModelIdleTimerId);
      KillTimer(hwnd, kDraftAutoSaveTimerId);
      cleanupCurrentSessionDraft();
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
bool hasFlag(const wchar_t* cmdLine, const wchar_t* flag) {
  if (!cmdLine || !flag || !*flag) return false;
  const std::wstring line = cmdLine;
  const size_t flagLen = wcslen(flag);
  size_t pos = 0;
  while ((pos = line.find(flag, pos)) != std::wstring::npos) {
    const bool leftOk = (pos == 0 || line[pos - 1] == L' ' || line[pos - 1] == L'\t');
    const size_t end = pos + flagLen;
    const bool rightOk = (end == line.size() || line[end] == L' ' || line[end] == L'\t');
    if (leftOk && rightOk) return true;
    pos = end;
  }
  return false;
}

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
    if (GetFileAttributesW((candidate + L"\\" + probe + L"\\model.onnx").c_str()) !=
            INVALID_FILE_ATTRIBUTES ||
        GetFileAttributesW((candidate + L"\\" + probe + L"\\inference.json").c_str()) !=
            INVALID_FILE_ATTRIBUTES) {
      return candidate;
    }
  }
  return dir + L"\\models";
}

}  // namespace

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE, PWSTR lpCmdLine, int nCmdShow) {
  SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX);
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

  // REL-02: Silent post-upgrade / enterprise deployment health check.
  // Verifies built-in config/catalog integrity and atomic OOXML write/cleanup without
  // touching network, creating a GUI window, or colliding with an existing instance.
  if (hasFlag(lpCmdLine, L"--health-check")) {
    tr::AppConfig hcCfg;
    tr::ModelCatalog hcCat;
    const bool cfgOk = tr::loadAppConfig(hcCfg);
    const bool catOk = tr::loadModelCatalog(hcCat);
    bool ioOk = false;
    wchar_t tmpDir[MAX_PATH] = {};
    if (GetTempPathW(MAX_PATH, tmpDir) > 0) {
      const std::wstring probe =
          std::wstring(tmpDir) + L"s2e_hc_" + std::to_wstring(GetCurrentProcessId()) + L".xlsx";
      std::vector<std::vector<std::string>> g0 = {{"项目", "金额"}, {"示例", "100.00"}};
      try {
        tr::writeXlsx(wideToUtf8(probe), g0);
        ioOk = (GetFileAttributesW(probe.c_str()) != INVALID_FILE_ATTRIBUTES);
      } catch (...) {
        ioOk = false;
      }
      DeleteFileW(probe.c_str());
    }
    return (cfgOk && catOk && ioOk) ? 0 : 1;
  }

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
        // Use SendMessageTimeoutW with SMTO_ABORTIFHUNG so a hung background instance cannot
        // silently swallow the user's launch.
        DWORD pid = 0;
        GetWindowThreadProcessId(existing, &pid);
        AllowSetForegroundWindow(pid);
        DWORD_PTR res = 0;
        if (SendMessageTimeoutW(existing, WM_APP_ACTIVATE, 0, 0, SMTO_ABORTIFHUNG | SMTO_BLOCK,
                                1500, &res) != 0) {
          CloseHandle(instanceMutex);
          return 0;
        }
      }
    }
  }

  g = new AppState();
  {
    wchar_t warpEnv[16] = {};
    const bool envWarp = GetEnvironmentVariableW(L"SNAP2EXCEL_WARP", warpEnv, ARRAYSIZE(warpEnv)) > 0 &&
                         warpEnv[0] != L'0';
    if ((lpCmdLine && wcsstr(lpCmdLine, L"--software-render") != nullptr) || envWarp) {
      g->forceWarpRender = true;
    }
  }
  const std::wstring configArg = argValue(lpCmdLine, L"--config");
  const std::wstring exportArg = argValue(lpCmdLine, L"--export");
  const bool copyExitArg = hasFlag(lpCmdLine, L"--copy") || hasFlag(lpCmdLine, L"--copy-tsv");
  const bool hasCliSettingsOverride =
      !configArg.empty() || !exportArg.empty() || copyExitArg || hasFlag(lpCmdLine, L"--styled") ||
      hasFlag(lpCmdLine, L"--no-styled") || !argValue(lpCmdLine, L"--cloud").empty() ||
      !argValue(lpCmdLine, L"--algorithm").empty() || !argValue(lpCmdLine, L"--pdf-dpi").empty() ||
      argValue(lpCmdLine, L"--pdf-no-merge") == L"1";
  // Never overwrite the GUI's settings.json during --config, --export, or CLI-override runs.
  g->persistSettings = !hasCliSettingsOverride;
  const bool customConfigLoaded = loadHotkeySettings(configArg);  // settings.json or --config
  if (hasFlag(lpCmdLine, L"--styled")) {
    g->xlsxSmartTypes = true;
    g->xlsxVisualStyle = true;
  } else if (hasFlag(lpCmdLine, L"--no-styled")) {
    g->xlsxSmartTypes = false;
    g->xlsxVisualStyle = false;
    g->xlsxVerifySums = false;
  }
  if (hasFlag(lpCmdLine, L"--no-sum-formulas")) {
    g->xlsxWriteSumFormulas = false;
  }
  if (hasFlag(lpCmdLine, L"--strict-offline") || hasFlag(lpCmdLine, L"--offline")) {
    g->strictOfflineMode = true;
    g->autoCheckUpdate = false;
  }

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
    tr::installCrashDumpHandler(L"gui", tr::exeDir() + L"\\logs");
  }
  const bool configLoaded = tr::loadAppConfig(g_config);
  g->modelsDir = findModelsDir(lpCmdLine);
  {
    const std::string mRoot = wideToUtf8(g->modelsDir);
    if (!mRoot.empty()) {
      auto joinM = [&](const std::string& sub, const char* defSub) {
        return mRoot + "/" + (sub.empty() ? std::string(defSub) : sub);
      };
      tr::NeuralModelPaths np;
      np.uvdoc = joinM(g_config.auxUvdoc, "UVDoc");
      np.superRes = joinM(g_config.auxSuperRes, "RealESRGAN_x4v3");
      np.watermarkDet = joinM(g_config.auxWatermarkDet, "WatermarkDet_YOLO11");
      np.lama = joinM(g_config.auxLama, "LaMa");
      tr::setNeuralServicePaths(np);
    }
  }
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
  int initX = CW_USEDEFAULT;
  int initY = CW_USEDEFAULT;
  int initW = 1360;
  int initH = 820;
  if (g->windowPlacementValid) {
    RECT savedRc{g->windowX, g->windowY, g->windowX + g->windowW, g->windowY + g->windowH};
    HMONITOR mon = MonitorFromRect(&savedRc, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{sizeof(mi)};
    if (GetMonitorInfoW(mon, &mi)) {
      const int workL = static_cast<int>(mi.rcWork.left);
      const int workT = static_cast<int>(mi.rcWork.top);
      const int workR = static_cast<int>(mi.rcWork.right);
      const int workB = static_cast<int>(mi.rcWork.bottom);
      const int workW = workR - workL;
      const int workH = workB - workT;
      initW = std::clamp(g->windowW, 720, std::max(720, workW));
      initH = std::clamp(g->windowH, 500, std::max(500, workH));
      initX = std::clamp(g->windowX, workL, std::max(workL, workR - initW));
      initY = std::clamp(g->windowY, workT, std::max(workT, workB - initH));
    } else {
      initX = g->windowX;
      initY = g->windowY;
      initW = g->windowW;
      initH = g->windowH;
    }
  }
  HWND hwnd = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP, kClassName,
                              L"表格识别工具 " APP_VERSION_W,
                              WS_OVERLAPPEDWINDOW,
                              initX, initY, initW, initH, nullptr, nullptr, hInstance,
                              nullptr);
  if (g->alwaysOnTop) {
    SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    syncControlStates();
  }
  int initialShow = nCmdShow;
  if (g->windowMaximized && nCmdShow != SW_SHOWMINIMIZED && nCmdShow != SW_SHOWMINNOACTIVE &&
      nCmdShow != SW_HIDE) {
    initialShow = SW_SHOWMAXIMIZED;
  }
  ShowWindow(hwnd, initialShow);
  UpdateWindow(hwnd);
  if (!configLoaded) {
    setInfoBar(InfoSeverity::Error,
               L"内置配置读取失败，模型选项可能不可用。请重新安装，或检查程序目录下的 config.json。");
  } else if (!configArg.empty() && !customConfigLoaded) {
    TR_LOG_WARN("gui", "failed to load --config file: %s", wideToUtf8(configArg).c_str());
    setInfoBar(InfoSeverity::Warning,
               L"无法读取 --config 指定的配置文件，已回退默认设置：" + configArg);
  }

  // Optional CLI automation: preload image/PDF, optionally run and export, then exit.
  if (!imageArg.empty()) {
    g->autoExportPath = exportArg;
    g->autoCopyAndExit = copyExitArg;
    const std::wstring wmFilterArg = argValue(lpCmdLine, L"--watermark-filter");
    if (!wmFilterArg.empty()) g->watermarkTextFilter = wideToUtf8(wmFilterArg);
    const std::wstring pdfPwdArg = argValue(lpCmdLine, L"--pdf-password");
    if (!pdfPwdArg.empty()) g->pdfOpts.password = wideToUtf8(pdfPwdArg);
    const std::wstring pdfPagesArg = argValue(lpCmdLine, L"--pdf-pages");
    if (!pdfPagesArg.empty()) g->pdfOpts.pageRange = wideToUtf8(pdfPagesArg);
    const std::wstring pdfDpiArg = argValue(lpCmdLine, L"--pdf-dpi");
    if (!pdfDpiArg.empty()) {
      const int d = _wtoi(pdfDpiArg.c_str());
      if (d >= 72 && d <= 600) g->pdfOpts.dpi = d;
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

  // SAVE-02: Startup crash-draft recovery (scans drafts\session_*.s2ew for dead PIDs).
  if (imageArg.empty() && exportArg.empty() && !copyExitArg) {
    const std::wstring draftDir = tr::exeDir() + L"\\drafts";
    WIN32_FIND_DATAW fd{};
    HANDLE hFind = FindFirstFileW((draftDir + L"\\session_*.s2ew").c_str(), &fd);
    if (hFind != INVALID_HANDLE_VALUE) {
      std::wstring foundDraft;
      do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) continue;
        const std::wstring fname = fd.cFileName;
        DWORD draftPid = 0;
        if (fname.size() > 13 && fname.rfind(L"session_", 0) == 0) {
          draftPid = (DWORD)_wtol(fname.c_str() + 8);
        }
        bool pidAlive = false;
        if (draftPid != 0 && draftPid != GetCurrentProcessId()) {
          HANDLE hp = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, draftPid);
          if (hp) {
            DWORD exitCode = 0;
            if (GetExitCodeProcess(hp, &exitCode) && exitCode == STILL_ACTIVE) pidAlive = true;
            CloseHandle(hp);
          }
        }
        if (!pidAlive) {
          foundDraft = draftDir + L"\\" + fname;
          break;
        }
      } while (FindNextFileW(hFind, &fd));
      FindClose(hFind);

      if (!foundDraft.empty()) {
        auto rec = tr::workspace_io::loadWorkspaceWithBackupFallback(wideToUtf8(foundDraft));
        if ((rec.status == tr::workspace_io::LoadStatus::Ok ||
             rec.status == tr::workspace_io::LoadStatus::OkFromBackup) &&
            !rec.session.sheets.empty()) {
          std::wstring prompt =
              L"检测到上次异常退出前自动保存的工作区草稿（共 " +
              std::to_wstring(rec.session.sheets.size()) + L" 张表）。\n";
          if (rec.status == tr::workspace_io::LoadStatus::OkFromBackup) {
            prompt += L"（主草稿写入中断，已从上一完整备份准备恢复）\n";
          }
          if (!rec.session.sourcePath.empty() && !rec.sourceExists) {
            prompt += L"注意：原文件已移动或缺失，仅恢复表格编辑内容（原图联动框已禁用）。\n";
          } else if (!rec.session.sourcePath.empty() && !rec.sourceFingerprintMatched) {
            prompt += L"注意：原文件已变更，仅恢复表格编辑内容（原图联动框已禁用）。\n";
          }
          prompt += L"\n· 点击「是」：恢复草稿副本\n· 点击「否」：丢弃此草稿\n· 点击「取消」：稍后处理";
          const int ans = MessageBoxW(hwnd, prompt.c_str(), L"恢复未保存草稿",
                                      MB_YESNOCANCEL | MB_ICONQUESTION);
          if (ans == IDYES) {
            if (rec.sourceExists && rec.sourceFingerprintMatched && !rec.session.sourcePath.empty()) {
              loadPreviewBitmap(utf8ToWide(rec.session.sourcePath), nullptr);
              g->imagePath = utf8ToWide(rec.session.sourcePath);
              g->activeSourceFingerprint = rec.session.sourceFingerprint;
            }
            g->tables.clear();
            g->tableMetas.clear();
            g->tableHistories.clear();
            for (const auto& sc : rec.session.sheets) {
              tr::TableResult trObj;
              trObj.sheetName = sc.current.sheetName;
              trObj.grid = sc.current.grid;
              trObj.spans = sc.current.spans;
              trObj.aligns = sc.current.aligns;
              trObj.cellConf = sc.current.extractModelConfGrid();
              trObj.cellBoxes = sc.current.extractBoxGrid();
              trObj.colPx.assign(sc.current.rawColPx.begin(), sc.current.rawColPx.end());
              trObj.rowPx.assign(sc.current.rawRowPx.begin(), sc.current.rawRowPx.end());
              g->tables.push_back(std::move(trObj));
              g->tableMetas.push_back(sc.current.meta);
              AppState::TableEditHistory hist;
              if (sc.hasOriginal) {
                hist.hasOriginal = true;
                hist.original.grid = sc.original.grid;
                hist.original.spans = sc.original.spans;
                hist.original.aligns = sc.original.aligns;
                hist.original.meta = sc.original.meta;
                hist.original.rawColPx = sc.original.rawColPx;
                hist.original.rawRowPx = sc.original.rawRowPx;
              }
              g->tableHistories.push_back(std::move(hist));
            }
            g->currentWorkspaceRev = std::max<uint64_t>(2, rec.session.savedCompositeRev + 1);
            g->savedWorkspaceRev = rec.session.savedCompositeRev;
            g->activeTable = -1;
            activateTable(std::clamp(rec.session.activeSheet, 0, (int)g->tables.size() - 1));
            syncControlStates();
            layoutUI();
            setInfoBar(InfoSeverity::Success, L"已恢复上次未保存的工作区草稿，请核对后及时导出保存。");
            DeleteFileW(foundDraft.c_str());
            DeleteFileW((foundDraft + L".bak").c_str());
          } else if (ans == IDNO) {
            DeleteFileW(foundDraft.c_str());
            DeleteFileW((foundDraft + L".bak").c_str());
          }
        }
      }
    }
  }

  // Startup auto update check (also re-triggerable via the titlebar GitHub update icon).
  if (imageArg.empty() && !g->strictOfflineMode && g_config.version > 0 &&
      !g_config.githubOwner.empty() && !g_config.githubRepo.empty()) {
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