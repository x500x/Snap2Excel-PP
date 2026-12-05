@echo off
call "<redacted-path>" >nul 2>&1
cd /d <redacted-path>
if not exist build mkdir build
rem GUI entry point is wWinMain, so /SUBSYSTEM:WINDOWS and wWinMainCRTStartup.
cl /nologo /std:c++17 /EHsc /MT /O2 /W3 /D_CRT_SECURE_NO_WARNINGS /DNOMINMAX /utf-8 /DUNICODE /D_UNICODE ^
  /I"<redacted-path>" /I"<redacted-path>" ^
  /I"<redacted-path>" ^
  /I"<redacted-path>" ^
  /Fo:<redacted-path> /Fd:<redacted-path> ^
  /c <redacted-path> <redacted-path>
cl /nologo /MT /Fe:<redacted-path> /SUBSYSTEM:WINDOWS ^
  <redacted-path> <redacted-path> <redacted-path> ^
  /link /LIBPATH:"<redacted-path>" ^
  /LIBPATH:"<redacted-path>" ^
  paddle_inference.lib common.lib phi.lib ^
  opencv_imgcodecs500.lib opencv_imgproc500.lib opencv_geometry500.lib opencv_flann500.lib opencv_features500.lib opencv_core500.lib ^
  libjpeg-turbo.lib libpng.lib zlib.lib libclapack.lib ^
  user32.lib gdi32.lib ole32.lib oleaut32.lib shell32.lib advapi32.lib comctl32.lib comdlg32.lib d2d1.lib dwrite.lib windowscodecs.lib
