@echo off
setlocal
rem --- Configure the MSVC x64 environment (no absolute path hard-coded) --------
rem Skip if cl is already available (e.g. from a Developer Command Prompt).
where /q cl
if not errorlevel 1 goto :msvc_ready

if defined VCVARS64 (
  call "%VCVARS64%" >nul 2>&1
  goto :msvc_ready
)

rem Locate Visual Studio without hard-coding a drive or path:
rem  1) registered installs are reported by vswhere (under Program Files (x86));
rem  2) otherwise derive the root from MSBuild.exe on PATH (portable layout).
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if exist "%VSWHERE%" for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath 2^>nul`) do set "VSDIR=%%i"
if not defined VSDIR for /f "delims=" %%m in ('where MSBuild.exe 2^>nul') do set "MB=%%m"
if not defined VSDIR if defined MB call set "VSDIR=%%MB:\MSBuild\Current\Bin\MSBuild.exe=%%"
if defined VSDIR if not exist "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" set "VSDIR="
if defined VSDIR call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" >nul 2>&1

:msvc_ready
where /q cl
if errorlevel 1 echo [!] MSVC 'cl' not found. Run from a Developer Command Prompt, or set VCVARS64 to the path of vcvars64.bat.

rem Build relative to this script's directory (repository root).
cd /d "%~dp0"
if not exist build mkdir build
rem Our sources are UTF-8 (Chinese UI strings); clipper.cpp is Latin-1, so it is compiled separately.
rem /W4 /WX: highest warning level, warnings are errors. Vendored clipper.cpp is built
rem at /W0 because it is not ours to clean up.
cl /nologo /std:c++17 /EHsc /MT /O2 /W4 /WX /D_CRT_SECURE_NO_WARNINGS /DNOMINMAX /utf-8 ^
  /I"src" /I"third_party" ^
  /I"third_party\paddle\include" ^
  /I"third_party\opencv5_install\include" ^
  /Fo:build\ /Fd:build\vc.pdb ^
  /c src\main.cpp src\recognizer.cpp src\cloud_ocr.cpp src\tencent_ocr.cpp
cl /nologo /std:c++17 /EHsc /MT /O2 /W0 /D_CRT_SECURE_NO_WARNINGS /DNOMINMAX ^
  /I"src" /I"third_party" ^
  /Fo:build\clipper.obj /c third_party\clipper.cpp
rem CLI exe icon: same resources/app.rc as the GUI (resources/app.ico).
rc /nologo /I resources /fo build\app.res resources\app.rc
cl /nologo /MT /Fe:build\Snap2Excel-PP-cli.exe ^
  build\main.obj build\recognizer.obj build\cloud_ocr.obj build\tencent_ocr.obj build\clipper.obj ^
  build\app.res ^
  /link /MANIFEST:NO /WX /LIBPATH:"third_party\paddle\lib" ^
  /LIBPATH:"third_party\opencv5_install\x64\vc17\staticlib" ^
  paddle_inference.lib common.lib phi.lib ^
  opencv_imgcodecs500.lib opencv_imgproc500.lib opencv_geometry500.lib opencv_flann500.lib opencv_features500.lib opencv_core500.lib ^
  libjpeg-turbo.lib libpng.lib zlib.lib libclapack.lib winhttp.lib windowscodecs.lib bcrypt.lib ^
  user32.lib gdi32.lib ole32.lib oleaut32.lib shell32.lib advapi32.lib

rem --- Ship the VC++ OpenMP runtime app-local -----------------------------------
rem mkldnn.dll (pulled in by paddle_inference.dll) imports VCOMP140.DLL from the VC++
rem Redistributable, which is not part of Windows. A missing or mismatched copy on the
rem user's machine makes the process fail at load with 0xC0000142
rem (STATUS_DLL_INIT_FAILED, "应用程序无法正常启动"). Copying the redistributable DLL
rem next to the exe makes the app self-contained and takes precedence over a broken
rem System32 copy. This file may be redistributed with the app.
set "VC_OMP="
if defined VCToolsRedistDir for /d %%d in ("%VCToolsRedistDir%x64\*OpenMP*") do set "VC_OMP=%%~d\vcomp140.dll"
if defined VC_OMP (
  copy /y "%VC_OMP%" build\ >nul
  echo [OK] vcomp140.dll copied next to the exe
) else (
  echo [!] vcomp140.dll not found under the VC++ Redistributable; mkldnn.dll needs it at runtime.
)
