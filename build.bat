@echo off
setlocal
rem --- Configure the MSVC x64 environment (no absolute path hard-coded) --------
rem Skip if cl is already available (e.g. from a Developer Command Prompt).
where /q cl
if errorlevel 1 (
  if defined VCVARS64 (
    call "%VCVARS64%" >nul 2>&1
  ) else (
    set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
    for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
    if defined VSDIR call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1
  )
  where /q cl
  if errorlevel 1 echo [!] MSVC 'cl' not found. Run from a Developer Command Prompt, or set VCVARS64 to the path of vcvars64.bat.
)

rem Build relative to this script's directory (repository root).
cd /d "%~dp0"
if not exist build mkdir build
rem Our sources are UTF-8 (Chinese UI strings); clipper.cpp is Latin-1, so it is compiled separately.
cl /nologo /std:c++17 /EHsc /MT /O2 /W3 /D_CRT_SECURE_NO_WARNINGS /DNOMINMAX /utf-8 ^
  /I"src" /I"third_party" ^
  /I"third_party\paddle\include" ^
  /I"third_party\opencv5_install\include" ^
  /Fo:build\ /Fd:build\vc.pdb ^
  /c src\main.cpp src\recognizer.cpp src\cloud_ocr.cpp
cl /nologo /std:c++17 /EHsc /MT /O2 /W3 /D_CRT_SECURE_NO_WARNINGS /DNOMINMAX ^
  /I"src" /I"third_party" ^
  /Fo:build\clipper.obj /c third_party\clipper.cpp
cl /nologo /MT /Fe:build\Snap2Excel-PP-cli.exe ^
  build\main.obj build\recognizer.obj build\cloud_ocr.obj build\clipper.obj ^
  /link /LIBPATH:"third_party\paddle\lib" ^
  /LIBPATH:"third_party\opencv5_install\x64\vc17\staticlib" ^
  paddle_inference.lib common.lib phi.lib ^
  opencv_imgcodecs500.lib opencv_imgproc500.lib opencv_geometry500.lib opencv_flann500.lib opencv_features500.lib opencv_core500.lib ^
  libjpeg-turbo.lib libpng.lib zlib.lib libclapack.lib winhttp.lib ^
  user32.lib gdi32.lib ole32.lib oleaut32.lib shell32.lib advapi32.lib
