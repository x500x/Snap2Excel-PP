@echo off
call "<redacted-path>" >nul 2>&1
cd /d <redacted-path>
if not exist build mkdir build
cl /nologo /std:c++17 /EHsc /MT /O2 /W3 /D_CRT_SECURE_NO_WARNINGS ^
  /I"<redacted-path>" /I"<redacted-path>" ^
  /I"<redacted-path>" ^
  /I"<redacted-path>" ^
  <redacted-path> <redacted-path> ^
  /Fo:<redacted-path> /Fd:<redacted-path> ^
  /link /OUT:<redacted-path> ^
  /LIBPATH:"<redacted-path>" ^
  /LIBPATH:"<redacted-path>" ^
  paddle_inference.lib common.lib phi.lib ^
  opencv_imgcodecs500.lib opencv_imgproc500.lib opencv_geometry500.lib opencv_flann500.lib opencv_features500.lib opencv_core500.lib ^
  libjpeg-turbo.lib libpng.lib zlib.lib libclapack.lib ^
  user32.lib gdi32.lib ole32.lib oleaut32.lib shell32.lib advapi32.lib
