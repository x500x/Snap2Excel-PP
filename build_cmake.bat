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

cd /d "%~dp0"
if exist build_cmake rmdir /s /q build_cmake
rem Use Ninja so CMake does not need to discover a Visual Studio instance.
cmake -S . -B build_cmake -G Ninja -DCMAKE_BUILD_TYPE=Release ^
  -DCMAKE_C_COMPILER=cl -DCMAKE_CXX_COMPILER=cl
cmake --build build_cmake
